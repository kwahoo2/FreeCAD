# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""Document interaction in VR for the built-in mode (Mod/VR).

Ported from freecad-xr-workbench (commonXR.py interact_* / check_menu_selection
and controllerXR.py picking ray). The secondary (right) controller is the
interaction hand; its trigger drives the active InteractMode:

  - TELEPORT:      release trigger -> teleport to the picked point (rayPick)
  - LINE_BUILDER:  trigger press adds polyline points, Draft wire on finish
  - CUBE_BUILDER:  press-drag-release creates/resizes a Part::Box
  - SELECT_MODE:   pick a document object, edit menu (delete, body, pad...)
  - DRAG_MODE:     drag the selected object with the controller
  - WORKING_PLANE: set a semi-transparent working plane tangent to a surface

All of this runs through Gui.VR events/state at INTERNAL_PRIORITY, so user
scripts (priority 0) can steal any event.

Coordinate systems: the XR scene graph applies rotation X(-90deg) + a model
scale (0.001 = mm to m by default, adjustable with the main-menu scale
slider) to the document scene (View3DInventorXRViewer's "workplace", same as
the workbench's doc_xr_transform), so scene (wSep) coords relate to document
(mm) coords as  p_scene = (s*x, s*z, -s*y)  of p_doc with s = model scale.
"""

import math
from enum import Enum

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer

from pivy.coin import (SoSeparator, SoSwitch, SO_SWITCH_ALL, SO_SWITCH_NONE,
                       SoVertexProperty, SoLineSet, SoBaseColor, SoSphere,
                       SoTranslation, SbVec3f, SbRotation, SoEnvironment)

import locomotion
import docinteraction as docInter
import preview as prCoin

PRIMARY_HAND = locomotion.PRIMARY_HAND
SECONDARY_HAND = locomotion.SECONDARY_HAND
INTERNAL_PRIORITY = locomotion.INTERNAL_PRIORITY

# scene <-> document conversion (rotation X(-90deg) + model scale, see module doc)
WORK_SCALE = 0.001  # default mm -> m scale, fallback when the VR API is missing


def _model_scale():
    """Current workplace model scale (mm -> m). The main-menu scale slider
    changes it at runtime, so the conversions must not use a constant."""
    try:
        s = Gui.VR.modelScale()
        if s and s > 0:
            return s
    except Exception:
        pass
    return WORK_SCALE
# NB: App.Rotation(axis, angle) takes the angle in DEGREES
_ROT_X_90 = App.Rotation(App.Vector(1, 0, 0), 90.0)    # scene -> doc rotation
_ROT_X_M90 = App.Rotation(App.Vector(1, 0, 0), -90.0)  # doc -> scene rotation


def scene_to_doc_pnt(v):
    """App.Vector in scene space (= OpenXR stage space; the world transform W is
    inside the scene graph) -> App.Vector in document (mm) space."""
    w = locomotion._world_placement().inverse()
    p = w.multVec(v)
    s = _model_scale()
    return App.Vector(p.x / s, -p.z / s, p.y / s)


def doc_to_scene_pnt(v):
    w = locomotion._world_placement()
    s = _model_scale()
    p = w.multVec(App.Vector(v.x * s, v.z * s, -v.y * s))
    return p


def scene_to_doc_placement(pos, rot):
    """Stage-space position/rotation (App types) -> App.Placement in doc space.
    Both the position AND the rotation go through the world transform W."""
    w = locomotion._world_placement()
    q = w.Rotation.Q
    w_rot_inv = App.Rotation(-q[0], -q[1], -q[2], q[3])  # conjugate = inverse
    rot_doc = _ROT_X_90.multiply(w_rot_inv.multiply(rot))
    return App.Placement(scene_to_doc_pnt(pos), rot_doc)


def doc_to_scene_placement(plac):
    w = locomotion._world_placement()
    rot_stage = w.Rotation.multiply(_ROT_X_M90.multiply(plac.Rotation))
    return doc_to_scene_pnt(plac.Base), rot_stage


class InteractMode(Enum):
    TELEPORT = 1
    LINE_BUILDER = 2
    CUBE_BUILDER = 3
    SELECT_MODE = 4
    DRAG_MODE = 5
    WORKING_PLANE = 6


mode = InteractMode.TELEPORT

_edit_active = False


def _begin_edit(names):
    """Start an async-renderer edit session for the given object names: they are
    drawn live from their Coin subtrees every frame instead of being re-extracted
    on every document change (smooth builders/drags). No-op without the async
    renderer (the standard Coin path already draws the live tree)."""
    global _edit_active
    if not names:
        return
    try:
        Gui.VR.beginEdit(list(names))
        _edit_active = True
    except Exception:
        pass


def _end_edit():
    """End the edit session: the edited objects return to the static batch."""
    global _edit_active
    if not _edit_active:
        return
    try:
        Gui.VR.endEdit()
    except Exception:
        pass
    _edit_active = False


def set_mode(m):
    global mode
    if m is not mode:
        # leaving a builder/drag mode ends any active edit session so the edited
        # objects return to the async renderer's static batch
        _end_edit()
        # any mode that needs a Python-owned worker ray re-establishes it on
        # the next tick; clear so modes without one (teleport, working plane,
        # cube builder) do not inherit a stale override
        _set_builder_ray(None)
    mode = m
    print("Interact mode:", mode)


def _set_builder_ray(point):
    """Hand the right-hand ray to the async renderer in builder modes: it stays
    visible regardless of the trigger and clips at the given stage-space placement
    point (with the hit sphere there). The placement point can be a snap point the
    GPU pick cannot see (SoPointSet preview vertices). None clears the override.
    No-op in the standard Coin renderer."""
    try:
        Gui.VR.setBuilderRay(point)
    except Exception:
        pass


# --- picking ray visual (ported from controllerXR.add_picking_ray) ----------

class pickingRay:
    def __init__(self):
        self.ray_node = SoSwitch()
        self.ray_node.whichChild = SO_SWITCH_NONE
        ray_sep = SoSeparator()
        self.ray_vtxs = SoVertexProperty()
        self.ray_vtxs.vertex.set1Value(0, 0, 0, 0)
        self.ray_vtxs.vertex.set1Value(1, 0, 0, 1)
        ray_line = SoLineSet()
        ray_line.vertexProperty = self.ray_vtxs
        self.ray_color = SoBaseColor()
        self.make_red()
        ray_sep.addChild(self.ray_color)
        ray_sep.addChild(ray_line)
        self.sph_trans = SoTranslation()
        self.sph_trans.translation.setValue(0, 0, 0)
        self.sph_node = SoSwitch()
        self.sph_node.whichChild = SO_SWITCH_NONE
        self.sph_node.addChild(self.sph_trans)
        ray_sph = SoSphere()
        ray_sph.radius.setValue(0.02)
        self.sph_node.addChild(ray_sph)
        ray_sep.addChild(self.sph_node)
        self.ray_node.addChild(ray_sep)

    def get_scenegraph(self):
        return self.ray_node

    def make_red(self):
        self.ray_color.rgb.setValue(1, 0, 0)

    def make_green(self):
        self.ray_color.rgb.setValue(0, 1, 0)

    def show(self):
        self.ray_node.whichChild = SO_SWITCH_ALL

    def hide(self):
        self.ray_node.whichChild = SO_SWITCH_NONE

    def update(self, start, direction, end=None):
        """Update the ray line; if end is given, show the hit sphere there.
        start/direction/end may be App.Vector or SbVec3f (indexed)."""
        self.ray_node.whichChild = SO_SWITCH_ALL
        if end is None:
            end_vec = App.Vector(start[0], start[1], start[2]) \
                + App.Vector(direction[0], direction[1], direction[2])
        else:
            end_vec = end
        self.ray_vtxs.vertex.set1Value(0, SbVec3f(start[0], start[1], start[2]))
        self.ray_vtxs.vertex.set1Value(1, SbVec3f(end_vec[0], end_vec[1], end_vec[2]))
        if end is not None:
            self.sph_node.whichChild = SO_SWITCH_ALL
            self.sph_trans.translation.setValue(SbVec3f(end[0], end[1], end[2]))
        else:
            self.sph_node.whichChild = SO_SWITCH_NONE


# --- shared pose helpers ------------------------------------------------------


def controller_scene_pose(hand):
    """(position, rotation) of a controller in scene space, App types.
    Same math as the C++ gizmo (see locomotion.controller_scene_pose):
    M_gizmo = M_cam * H^-1 * M_local, M_cam = H * W."""
    return locomotion.controller_scene_pose(hand)


def ray_from_controller(hand):
    pose = controller_scene_pose(hand)
    if pose is None:
        return None, None
    pos, rot = pose
    return pos, rot.multVec(App.Vector(0, 0, -1))


def head_scene_pose():
    """Head pose in scene space: M_cam = H * W (same as the C++ camera)."""
    return locomotion.head_scene_pose()


def world_pick(origin, direction, max_dist=None):
    """Gui.VR.rayPick in scene space; returns the hit dict or None.
    max_dist filters out far hits (used by the builders)."""
    hit = Gui.VR.rayPick((origin.x, origin.y, origin.z),
                         (direction.x, direction.y, direction.z))
    if hit is None:
        return None
    if max_dist is not None:
        p = hit["point"]
        d = math.sqrt((p[0] - origin.x) ** 2 + (p[1] - origin.y) ** 2
                      + (p[2] - origin.z) ** 2)
        if d > max_dist + 1e-4:
            return None
    return hit


# --- module state ---------------------------------------------------------------

_ray = None            # secondary-hand picking ray
_geo_prev = None       # preview.coinPreview
_status_label = None   # label glued to the secondary hand
_edit_menu = None      # menu.editCoinMenu, attached by menus.py
_tick_timer = None
_watcher = None
_started = False
_gui_root = None
_environ = None
_pick_root = None
_prev_trig = 0.0       # previous analog trigger value of the secondary hand
_prev_pick_id = 0      # last GPU-picked primitive-group id reported to the console


def attach_edit_menu(edit_menu):
    global _edit_menu
    _edit_menu = edit_menu


def set_status(text):
    if _status_label is not None:
        _status_label.set_text(text)


def _notify_menu_content_changed():
    """Async renderer: re-extract the menu scenegraphs so color/text changes
    become visible in VR; no-op in the standard Coin renderer."""
    try:
        Gui.VR.menuContentChanged()
    except Exception:
        pass


def notify_menu_opened():
    """Called by menus.py when the main menu opens: finish any open building."""
    _set_builder_ray(None)
    if _ray is not None:
        _ray.hide()
    if _geo_prev is not None:
        _geo_prev.clean_polyline_preview()
        _geo_prev.clean_feature_preview()
    docInter.finish_building()


def _teleport():
    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return
    hit = world_pick(origin, direction)
    if not hit:
        return
    point = hit["point"]  # stage space (world transform is inside the scene graph)
    head = Gui.VR.headPose()
    t_hmd = App.Vector(*head["position"])
    world = locomotion._world_placement()
    # move the world so the hit point ends up right below the head
    target = t_hmd - App.Vector(0, head["position"][1], 0)
    t_teleport = target - App.Vector(point[0], point[1], point[2])
    new_world = App.Placement(t_teleport, App.Rotation()).multiply(world)
    locomotion._apply_world_transform(new_world)


def _on_trigger_released(name, hand):
    if hand != SECONDARY_HAND:
        return False
    if mode == InteractMode.TELEPORT:
        _teleport()
    return True  # consume: the secondary trigger is dedicated to interaction


# --- interaction modes -----------------------------------------------------------


def _view():
    return Gui.ActiveDocument.ActiveView


def _interact_line_builder(trig, just_pressed):
    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return
    hp = head_scene_pose()
    if hp is not None:
        _geo_prev.update_hmd(SbRotation(hp[1].Q), SbVec3f(hp[0].x, hp[0].y, hp[0].z))
    start_vtx, end_vtx = _geo_prev.get_vertex_pair_pos()
    if start_vtx:
        s_doc = scene_to_doc_pnt(App.Vector(start_vtx[0], start_vtx[1], start_vtx[2]))
        e_doc = scene_to_doc_pnt(App.Vector(end_vtx[0], end_vtx[1], end_vtx[2]))
        _geo_prev.update_coord_label((e_doc.x, e_doc.y, e_doc.z))
        _geo_prev.update_length_label((e_doc - s_doc).Length)
    hit = world_pick(origin, direction, max_dist=1.0)
    if hit:
        p = hit["point"]
        point = App.Vector(p[0], p[1], p[2])
        _ray.update(origin, direction, point)
    else:
        point = origin + direction
        _ray.update(origin, direction)
    # async renderer: the worker ray cannot see the SoPointSet snap vertices, so
    # Python feeds the authoritative placement point -- the ray stays visible and
    # clips exactly where the next point will land (also with the trigger up,
    # matching the always-visible Coin ray of this mode)
    _set_builder_ray((point.x, point.y, point.z))
    if just_pressed:
        _geo_prev.add_polyline_node(SbVec3f(point.x, point.y, point.z))
        docInter.add_polyline_point(scene_to_doc_pnt(point))
    else:
        _geo_prev.move_last_polyline_node(SbVec3f(point.x, point.y, point.z))


def _interact_cube_builder(trig, just_pressed, just_released):
    pose = controller_scene_pose(SECONDARY_HAND)
    if pose is None:
        return
    _ray.hide()
    con_plac_doc = scene_to_doc_placement(*pose)
    if just_pressed:
        name = docInter.add_cube(con_plac_doc)
        # edit session: the cube is drawn live from its Coin subtree while it is
        # resized, instead of re-extracting the whole scene on every tick
        _begin_edit([name])
    elif trig >= 0.5:
        docInter.resize_cube(con_plac_doc)
    elif just_released:
        _end_edit()
        docInter.recompute()


def _pick_menu(menu_sep, origin, direction):
    """Ray-pick a menu scenegraph (pivy). Returns (picked, tail, texcoords, point)."""
    from pivy.coin import SoRayPickAction, SbViewportRegion
    action = SoRayPickAction(SbViewportRegion(1024, 1024))
    action.setRay(SbVec3f(origin.x, origin.y, origin.z),
                  SbVec3f(direction.x, direction.y, direction.z), 0.01, 10000.0)
    action.apply(menu_sep)
    picked = action.getPickedPoint()
    if not picked:
        return None, None, None, None
    tail = picked.getPath().getTail()
    tex = picked.getTextureCoords()
    point = picked.getPoint()
    return picked, tail, (tex[0], tex[1], tex[2], tex[3]), (point[0], point[1], point[2])


def process_edit_selection(widget):
    """Handles picks in the edit menu (called from the tick)."""
    if widget is None or _edit_menu is None:
        return
    name = widget.name
    App.Console.PrintMessage("VR edit menu: %s\n" % name)
    if name == "close_button":
        docInter.cancel_edit_mode()
        _edit_menu.hide_menu()
        _edit_menu.close_button.select(False)
    elif name == "del_obj_button":
        docInter.delete_sel_obj()
        docInter.clear_selection()
        _edit_menu.del_obj_button.select(False)
    elif name == "new_body_button":
        docInter.create_body(add_obj=True)
        _edit_menu.new_body_button.select(False)
    elif name == "pad_button":
        docInter.create_pad()
    elif name == "pocket_button":
        docInter.create_pocket()
    elif name == "toggle_body_vis_button":
        docInter.toggle_active_body_visibility()
        _edit_menu.toggle_body_vis_button.select(False)
    elif name == "deselect_body_button":
        docInter.deselect_body()
        _edit_menu.deselect_body_button.select(False)
    set_status(docInter.get_selection_label())
    # button colors changed: the async renderer must re-extract the menu batches
    _notify_menu_content_changed()
    # the selection may have changed (eg. object deleted): refresh Pad/Pocket
    _edit_menu.update_feature_buttons(docInter.can_pad(), docInter.can_pocket())


def _interact_select_mode(trig, just_pressed, just_released):
    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return
    pose = controller_scene_pose(SECONDARY_HAND)
    con_plac_doc = scene_to_doc_placement(*pose)
    # the ray stays visible for the whole mode and follows the controller
    # (red while the trigger is up) - it helps aiming at objects and at the
    # edit-menu buttons
    _ray.show()
    _ray.update(origin, direction)   # branches below may override the end point
    menu_picked, tail, tex, menu_point = (None, None, None, None)
    if _edit_menu is not None:
        menu_picked, tail, tex, menu_point = _pick_menu(
            _edit_menu.get_menu_scenegraph(), origin, direction)
        # hover feedback: light up the button under the ray so the user sees
        # what a trigger release would activate (and that the ray actually hits
        # the menu instead of the geometry behind it)
        hover = None
        if menu_picked and not _edit_menu.is_hidden():
            hover = _edit_menu.widget_by_tail(tail)
        if _edit_menu.set_hover(hover):
            _notify_menu_content_changed()
    if just_pressed:
        # trigger down: the worker ray returns to its normal trigger-held
        # behavior (menu hit / GPU pick clip) -- the aiming override from
        # trigger-up ticks must not persist and override the GPU pick clip;
        # an edit drag re-establishes its own override on the next ticks
        _set_builder_ray(None)
    if (_edit_menu is None or _edit_menu.is_hidden() or not docInter.has_obj()):
        # menu invisible: assume the user finished the last job and wants to
        # select a new object for editing
        if just_pressed:
            docInter.clear_selection()
            hit = world_pick(origin, direction, max_dist=1.0)
            picked_doc = None
            if hit:
                p = hit["point"]
                picked_doc = scene_to_doc_pnt(App.Vector(p[0], p[1], p[2]))
            docInter.select_object(con_plac_doc, _view(), picked_doc)
            sel = docInter.get_sel_vec()
            if sel is not None:
                _ray.show()
                _ray.make_green()
                p_scene = doc_to_scene_pnt(sel)
                _ray.update(origin, direction, p_scene)
                if _edit_menu is not None:
                    _edit_menu.update_location(
                        SbVec3f(origin.x, origin.y, origin.z),
                        SbRotation(pose[1].Q))
                    _edit_menu.update_feature_buttons(
                        docInter.can_pad(), docInter.can_pocket())
                    _edit_menu.show_menu()
            set_status(docInter.get_selection_label())
    else:
        # during an active pad/pocket drag the ray belongs to the edit, even
        # when it crosses the floating edit menu (the menu is glued near the
        # controller and can sit between the hand and the edited object)
        dragging = docInter.edit_drag_active()
        if just_pressed and not menu_picked:
            # start editing only if the menu wasn't accidentally hit
            docInter.set_start_edit(con_plac_doc, _view())
            # edit session for pad/pocket: the feature is drawn live from its
            # Coin subtree while its length is dragged, instead of re-extracting
            # the scene on every recompute
            fname = docInter.get_edit_feature_name()
            if fname:
                _begin_edit([fname])
        elif trig >= 0.5 and (not menu_picked or dragging):
            _ray.show()
            s_pnt = docInter.update_edit_transf(con_plac_doc)
            if s_pnt is not None:
                p_scene = doc_to_scene_pnt(s_pnt)
                _ray.update(origin, direction, p_scene)
                # async renderer: the edited feature is drawn live and excluded
                # from the worker's static batch, so the GPU pick would clip the
                # ray at random geometry behind it -- Python owns the ray during
                # the drag and clips it at the edit point (same override as the
                # drag mode)
                _set_builder_ray((p_scene.x, p_scene.y, p_scene.z))
                hp = head_scene_pose()
                if hp is not None:
                    _geo_prev.update_hmd(SbRotation(hp[1].Q),
                                         SbVec3f(hp[0].x, hp[0].y, hp[0].z))
                edit_mode, length = docInter.get_edit_info()
                if edit_mode is not docInter.EditMode.NONE:
                    _geo_prev.set_feature_label(edit_mode.name, length, SbVec3f(p_scene.x, p_scene.y, p_scene.z))
    if just_released:
        # the ray itself stays visible (red on the next idle frame), only the
        # feature label is hidden
        _geo_prev.clean_feature_preview()  # hide the label
        _end_edit()  # end any pad/pocket edit session (no-op when none active)
        if menu_picked and not docInter.edit_drag_active():
            widget = _edit_menu.find_picked_widget(tail, tex, menu_point)
            process_edit_selection(widget)
        else:
            # after finishing the edit, the user has to select an object again
            docInter.set_finish_edit()
            _edit_menu.deselect_all_buttons()
            _edit_menu.hide_menu()
            set_status(docInter.get_selection_label())
            _notify_menu_content_changed()
    elif trig < 0.5:
        # trigger up: aiming. Keep the worker ray visible via the Python-owned
        # override (the Coin ray node is not drawn in the async renderer and
        # the worker ray is trigger-gated): clip at the menu button under the
        # ray, else at the aimed surface point, else 1 m ahead. Picking stays
        # trigger-gated in the worker (raw ray length 0 -> no GPU pick).
        _ray.make_red()
        if menu_picked:
            end = App.Vector(menu_point[0], menu_point[1], menu_point[2])
        else:
            hit = world_pick(origin, direction, max_dist=1.0)
            if hit:
                p = hit["point"]
                end = App.Vector(p[0], p[1], p[2])
            else:
                end = origin + direction * 1.0
        _ray.update(origin, direction, end)
        _set_builder_ray((end.x, end.y, end.z))


def _interact_drag_mode(trig, just_pressed, just_released):
    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return
    pose = controller_scene_pose(SECONDARY_HAND)
    con_plac_doc = scene_to_doc_placement(*pose)
    if just_pressed:
        docInter.clear_selection()
        hit = world_pick(origin, direction, max_dist=1.0)
        picked_doc = None
        if hit:
            p = hit["point"]
            picked_doc = scene_to_doc_pnt(App.Vector(p[0], p[1], p[2]))
        docInter.select_object(con_plac_doc, _view(), picked_doc)
        sel = docInter.get_sel_vec()
        if sel is not None:
            # edit session: the dragged objects are drawn live from their Coin
            # subtrees while moving, instead of re-extracting the scene per tick
            _begin_edit(docInter.drag_edit_object_names())
            _ray.show()
            _ray.make_green()
            p_scene = doc_to_scene_pnt(sel)
            _ray.update(origin, direction, p_scene)
            # async renderer: while dragged, the object is drawn live and
            # excluded from the worker's static batch, so the worker's GPU pick
            # would clip the ray at random geometry behind it. Python owns the
            # ray instead and clips it at the grab point, which moves with the
            # object (same override mechanism as the line builder)
            _set_builder_ray((p_scene.x, p_scene.y, p_scene.z))
        elif hit:
            # grab missed: keep the worker ray visible and clipped at the
            # aimed point (the override from the aiming ticks would otherwise
            # go stale while the trigger is held)
            p = hit["point"]
            _set_builder_ray((p[0], p[1], p[2]))
    elif trig >= 0.5:
        _ray.show()
        _ray.update(origin, direction)
        s_pnt = docInter.drag_object(con_plac_doc)
        if s_pnt is not None:
            p_scene = doc_to_scene_pnt(s_pnt)
            _ray.update(origin, direction, p_scene)
            _set_builder_ray((p_scene.x, p_scene.y, p_scene.z))
    else:
        _end_edit()
        # trigger up: keep the ray visible so the user can aim at the next
        # object -- in the async renderer the Coin ray node is not drawn and
        # the worker ray is trigger-gated, so Python owns the worker ray here
        # too (same override as during the drag): it stays visible and clips
        # at the aimed surface point. Picking stays trigger-gated in the
        # worker (the raw ray length is 0, so the GPU pick does not run).
        _ray.make_red()
        _ray.show()
        hit = world_pick(origin, direction, max_dist=1.0)
        if hit:
            p = hit["point"]
            end = App.Vector(p[0], p[1], p[2])
        else:
            end = origin + direction * 1.0
        _ray.update(origin, direction, end)
        _set_builder_ray((end.x, end.y, end.z))


def _interact_working_plane(trig, just_released=False):
    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return
    pose = controller_scene_pose(SECONDARY_HAND)
    _ray.make_red()
    if trig >= 0.5:
        _ray.show()
        # do not pick the old plane while setting the new location
        _geo_prev.make_plane_pickable(False)
        hit = world_pick(origin, direction, max_dist=1.0)
        if hit:
            p = hit["point"]
            n = hit["normal"]
            point = App.Vector(p[0], p[1], p[2])
            normal = App.Vector(n[0], n[1], n[2])
            rot = App.Rotation(App.Vector(0, 0, 1), normal)
            _ray.update(origin, direction, point)
        else:
            point = origin + direction
            rot = pose[1]
            _ray.update(origin, direction)
        _geo_prev.update_working_plane(
            SbVec3f(point.x, point.y, point.z), SbRotation(rot.Q))
    else:
        _ray.hide()
        _geo_prev.make_plane_pickable(True)


def _tick():
    global _prev_trig, _prev_pick_id
    if not Gui.VR.isActive():
        return
    # document changes are forwarded by the document observer (_SceneChangeObserver,
    # registered in _start) plus the C++-side scene child count check; no per-tick
    # scan of all document objects here -- too expensive on huge models
    state = Gui.VR.controllerState(SECONDARY_HAND)
    if state is None or not state["poseActive"]:
        return
    trig = state["actions"].get("trigger", 0.0)
    # during a drag the grabbed object is drawn live and excluded from the
    # worker's static batch, so the GPU pick hits random geometry behind it:
    # no preselection highlight and no pick report while the trigger is held
    dragging = mode == InteractMode.DRAG_MODE and trig >= 0.5
    # the preselection highlight is noise while a builder mode uses the ray for
    # placement (e.g. the cube being resized would light up under the ray)
    try:
        Gui.VR.setPickHighlightEnabled(
            not dragging
            and mode not in (InteractMode.LINE_BUILDER, InteractMode.CUBE_BUILDER))
    except Exception:
        pass
    just_pressed = _prev_trig < 0.5 <= trig
    just_released = _prev_trig >= 0.5 > trig
    _prev_trig = trig

    # report the GPU-picked object while the trigger is held (async renderer only);
    # printed only when the picked id changes, to avoid spamming every tick
    if trig >= 0.5 and not dragging and hasattr(Gui.VR, "gpuPick"):
        r = Gui.VR.gpuPick()
        pid = r.get("id") if r else 0
        if pid != _prev_pick_id:
            _prev_pick_id = pid
            if r:
                msg = "VR gpuPick: id=%s object=%s part=%s kind=%s point=%s normal=%s\n" % (
                    r.get("id"), r.get("object"), r.get("part"), r.get("kind"),
                    tuple(round(v, 3) for v in r["point"]),
                    tuple(round(v, 3) for v in r.get("normal", (0, 0, 0))))
            else:
                msg = "VR gpuPick: no hit\n"
            App.Console.PrintMessage(msg)
            print(msg, end="", flush=True)
    else:
        _prev_pick_id = 0

    # keep the status label glued to the secondary controller
    pose = controller_scene_pose(SECONDARY_HAND)
    if pose is not None and _status_label is not None:
        pos, rot = pose
        _status_label.set_location(
            SbVec3f(pos.x - 0.1, pos.y, pos.z), SbRotation(rot.Q))

    origin, direction = ray_from_controller(SECONDARY_HAND)
    if origin is None:
        return

    if mode == InteractMode.TELEPORT:
        if trig >= 0.5:
            hit = world_pick(origin, direction)
            if hit:
                p = hit["point"]
                _ray.update(origin, direction, App.Vector(p[0], p[1], p[2]))
            else:
                _ray.update(origin, direction)
        else:
            _ray.hide()
    elif mode == InteractMode.LINE_BUILDER:
        _interact_line_builder(trig, just_pressed)
    elif mode == InteractMode.CUBE_BUILDER:
        _interact_cube_builder(trig, just_pressed, just_released)
    elif mode == InteractMode.SELECT_MODE:
        _interact_select_mode(trig, just_pressed, just_released)
    elif mode == InteractMode.DRAG_MODE:
        _interact_drag_mode(trig, just_pressed, just_released)
    elif mode == InteractMode.WORKING_PLANE:
        _interact_working_plane(trig, just_released)


# --- session start/stop -----------------------------------------------------------


class _SceneChangeObserver:
    """Forwards document changes to the async renderer (scene re-extraction,
    throttled C++-side). O(1) per change -- unlike scanning all document objects
    on every tick, which is expensive on models with tens of thousands of objects."""
    def _notify(self):
        try:
            Gui.VR.sceneContentChanged()
        except Exception:
            pass
    def slotChangedObject(self, obj, prop):
        self._notify()
    def slotNewObject(self, obj):
        self._notify()
    def slotDeletedObject(self, obj):
        self._notify()


_doc_observer = None


def _start():
    global _ray, _geo_prev, _status_label, _tick_timer, _started, _gui_root, _prev_trig, _pick_root, _prev_pick_id, _doc_observer
    if _started:
        return
    root = Gui.VR.guiRoot()
    if root is None:
        return
    _gui_root = root
    _started = True
    _prev_trig = 0.0
    _prev_pick_id = 0
    _set_builder_ray(None)  # clear any stale builder-ray override

    _ray = pickingRay()
    root.addChild(_ray.get_scenegraph())

    # ambient light: without it sides facing away from the directional
    # lights render almost black (same approach as the freecad-xr-workbench)
    global _environ
    _environ = SoEnvironment()
    amb = App.ParamGet("User parameter:BaseApp/Preferences/Mod/VR") \
        .GetInt("AmbientLightIntesity", 40) / 100.0
    _environ.ambientIntensity.setValue(amb)
    root.addChild(_environ)

    # preview geometry goes under wSep (pickRoot) so Gui.VR.rayPick() can hit
    # the polyline snap points and the working plane; still stage space
    global _pick_root
    _pick_root = Gui.VR.pickRoot() or root
    _geo_prev = prCoin.coinPreview()
    _pick_root.addChild(_geo_prev.get_scenegraph())

    from menu import labelWidget
    _status_label = labelWidget("label", "Pick teleport destination", 0.2)
    _status_label.set_location(SbVec3f(-0.1, 0.0, 0.0), SbRotation())
    root.addChild(_status_label.get_scenegraph())

    _tick_timer = QTimer()
    _tick_timer.setInterval(30)
    _tick_timer.timeout.connect(_tick)
    _tick_timer.start()

    Gui.VR.addEventHandler(_on_trigger_released, event="trigger_released",
                           priority=INTERNAL_PRIORITY)
    locomotion.add_world_listener(_on_world_delta)
    _doc_observer = _SceneChangeObserver()
    App.addDocumentObserver(_doc_observer)


def _on_world_delta(delta):
    """The world transform changed (stick/teleport): re-anchor the preview
    geometry so it stays glued to the world instead of the view."""
    if _geo_prev is not None:
        _geo_prev.transform_all(delta)


def _stop():
    global _ray, _geo_prev, _status_label, _tick_timer, _started, _gui_root, _pick_root, _doc_observer
    if not _started:
        return
    _started = False
    try:
        Gui.VR.removeEventHandler(_on_trigger_released)
    except ValueError:
        pass
    locomotion.remove_world_listener(_on_world_delta)
    if _doc_observer is not None:
        try:
            App.removeDocumentObserver(_doc_observer)
        except Exception:
            pass
        _doc_observer = None
    if _tick_timer is not None:
        _tick_timer.stop()
        _tick_timer = None
    if _gui_root is not None:
        if _ray is not None:
            _gui_root.removeChild(_ray.get_scenegraph())
        if _geo_prev is not None and _pick_root is not None:
            _pick_root.removeChild(_geo_prev.get_scenegraph())
        if _status_label is not None:
            _gui_root.removeChild(_status_label.get_scenegraph())
    _ray = None
    _geo_prev = None
    _status_label = None
    _gui_root = None
    _pick_root = None


def _watch():
    try:
        active = bool(Gui.VR.isActive())
    except Exception:
        return
    if active and not _started:
        _start()
    elif not active and _started:
        _stop()


def start_watcher():
    """Start watching for VR sessions. Called from InitGui.py."""
    global _watcher
    if _watcher is not None:
        return
    _watcher = QTimer()
    _watcher.setInterval(250)
    _watcher.timeout.connect(_watch)
    _watcher.start()
