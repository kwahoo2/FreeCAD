# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""VR menu system glue for the built-in VR mode (Mod/VR).

Ported from freecad-xr-workbench (commonXR.py check_menu_selection /
process_menu_selection + controllerXR picking ray). The menu scenegraph is
attached to the GUI root of the XR scene (Gui.VR.guiRoot()) and is operated
with the primary (left) controller trigger:

  - trigger_pressed on the primary hand: show the menu at the controller
    pose and show the picking ray
  - while the trigger is held: the ray visually tracks the hovered widget
  - trigger_released: pick the widget under the ray and process it, then
    hide the ray and the menu (after a short delay)

All of this goes through the Gui.VR event handlers at INTERNAL_PRIORITY, so
user scripts (default priority 0) can steal any of these events.
"""

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer

from pivy.coin import (SoSeparator, SoSwitch, SO_SWITCH_ALL, SO_SWITCH_NONE,
                       SoVertexProperty, SoLineSet, SoBaseColor, SoSphere,
                       SoTranslation, SbVec3f, SbVec4f, SbRotation,
                       SoRayPickAction, SbViewportRegion)

import menu as menuCoin
import locomotion

PRIMARY_HAND = locomotion.PRIMARY_HAND
SECONDARY_HAND = locomotion.SECONDARY_HAND
INTERNAL_PRIORITY = locomotion.INTERNAL_PRIORITY

NEAR_PLANE = 0.01
FAR_PLANE = 10000.0
VP_REG = SbViewportRegion(1024, 1024)

PREF_PATH = "User parameter:BaseApp/Preferences/Mod/VR"


def _prefs():
    return App.ParamGet(PREF_PATH)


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
        self.ray_color.rgb.setValue(1, 0, 0)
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

    def show(self):
        self.ray_node.whichChild = SO_SWITCH_ALL

    def hide(self):
        self.ray_node.whichChild = SO_SWITCH_NONE

    def update(self, start, direction, end=None):
        """Update the ray line; if end is given, show the hit sphere there."""
        self.ray_node.whichChild = SO_SWITCH_ALL
        end_vec = end if end is not None else start + direction
        self.ray_vtxs.vertex.set1Value(0, start)
        self.ray_vtxs.vertex.set1Value(1, end_vec)
        if end is not None:
            self.sph_node.whichChild = SO_SWITCH_ALL
            self.sph_trans.translation.setValue(end)
        else:
            self.sph_node.whichChild = SO_SWITCH_NONE


# --- menu controller ---------------------------------------------------------

_con_menu = None       # menuCoin.mainCoinMenu
_ray = None            # pickingRay
_status_label = None   # menuCoin.labelWidget glued to the secondary hand
_tick_timer = None
_hide_timer = None     # single shot, hides the menu after a selection
_watcher = None
_started = False
_gui_root = None


def menu_visible():
    return _con_menu is not None and not _con_menu.is_hidden()


def _controller_scene_pose(hand):
    """(position, rotation) of a controller in scene space (gizmo pose)."""
    state = Gui.VR.controllerState(hand)
    world = locomotion._world_placement()
    r_local = locomotion._quat_to_rotation(state["orientation"])
    t_local = App.Vector(*state["position"])
    pos = t_local + r_local.multVec(world.Base)
    rot = r_local.multiply(world.Rotation)
    return pos, rot


def _ray_from_controller(hand):
    pos, rot = _controller_scene_pose(hand)
    direction = rot.multVec(App.Vector(0, 0, -1))
    return pos, direction


def _pick(separator, start, direction):
    """Ray-pick a scenegraph; returns (picked_point, tail, tex_coords, point)."""
    action = SoRayPickAction(VP_REG)
    action.setRay(SbVec3f(start.x, start.y, start.z),
                  SbVec3f(direction.x, direction.y, direction.z),
                  NEAR_PLANE, FAR_PLANE)
    action.apply(separator)
    picked = action.getPickedPoint()
    if not picked:
        return None, None, None, None
    tail = picked.getPath().getTail()
    tex = picked.getTextureCoords()
    point = picked.getPoint()
    return picked, tail, (tex[0], tex[1], tex[2], tex[3]), (point[0], point[1], point[2])


def _on_trigger_pressed(name, hand):
    if hand != PRIMARY_HAND:
        return False
    # menus are independent from controller gizmos; the location stays
    # after showing the menu until it is hidden and shown again
    if _con_menu.is_hidden():
        pos, rot = _controller_scene_pose(hand)
        _con_menu.update_location(SbVec3f(pos.x, pos.y, pos.z), SbRotation(rot.Q))
    if _hide_timer is not None:
        _hide_timer.stop()
    _con_menu.show_menu()
    locomotion.set_menu_visible(True)
    _ray.show()
    return True  # consume: the primary trigger is dedicated to the menu


def _on_trigger_released(name, hand):
    if hand != PRIMARY_HAND:
        return False
    if _con_menu.is_hidden():
        return True  # no menu open: nothing to pick, still consume the event
    start, direction = _ray_from_controller(hand)
    picked, tail, tex, point = _pick(_con_menu.get_menu_scenegraph(), start, direction)
    if picked is not None:
        widget = _con_menu.find_picked_widget(tail, tex)
        _process_menu_selection(widget)
        _ray.update(start, direction, SbVec3f(*point))
    else:
        _ray.update(start, direction)
    _ray.hide()
    # hide delay allows the user to see what they have chosen
    _hide_timer.start(2000)
    return True


def _tick():
    if not Gui.VR.isActive() or _con_menu is None:
        return
    # while the menu is shown and the primary trigger is held, track the
    # hovered widget with the ray
    if menu_visible():
        state = Gui.VR.controllerState(PRIMARY_HAND)
        if state and state["actions"].get("trigger", 0.0) >= 0.5:
            start, direction = _ray_from_controller(PRIMARY_HAND)
            picked, tail, tex, point = _pick(_con_menu.get_menu_scenegraph(), start, direction)
            if picked is not None:
                _ray.update(start, direction, SbVec3f(*point))
            else:
                _ray.update(start, direction)
        # keep the status label glued to the secondary controller
        if _status_label is not None:
            pos, rot = _controller_scene_pose(SECONDARY_HAND)
            _status_label.set_location(
                SbVec3f(pos.x - 0.1, pos.y, pos.z), SbRotation(rot.Q))


def _process_menu_selection(widget):
    if widget is None:
        return
    name = widget.name
    prefs = _prefs()
    if name == "free_mov_button":
        prefs.SetString("Movement", "FREE")
        locomotion.set_scheme("FREE")
    elif name == "arch_mov_button":
        prefs.SetString("Movement", "ARCH")
        locomotion.set_scheme("ARCH")
    elif name == "lock_floor_button":
        enabled = not locomotion.lock_to_floor
        locomotion.set_lock_to_floor(enabled)
        prefs.SetBool("LockToFloor", enabled)
        _con_menu.lock_floor_button.select(enabled)
    elif name == "lin_speed_slider":
        locomotion.user_mov_speed = widget.value
        prefs.SetInt("LinearSpeed", round(widget.value * 100))
    elif name == "rot_speed_slider":
        locomotion.user_rot_speed = widget.value
        prefs.SetInt("RotationalSpeed", round(widget.value * 100))
    elif name == "teleport_mode_button":
        _status_label.set_text("Pick teleport destination")
    elif name == "close_button":
        _con_menu.hide_menu()
        locomotion.set_menu_visible(False)
        _con_menu.close_button.select(False)


def _read_preferences():
    prefs = _prefs()
    locomotion.user_mov_speed = prefs.GetInt("LinearSpeed", 50) / 100.0
    locomotion.user_rot_speed = prefs.GetInt("RotationalSpeed", 50) / 100.0
    locomotion.set_scheme(prefs.GetString("Movement", "FREE"))
    locomotion.set_lock_to_floor(prefs.GetBool("LockToFloor", False))
    if locomotion.scheme == "FREE":
        _con_menu.select_widget_by_name("free_mov_button")
    else:
        _con_menu.select_widget_by_name("arch_mov_button")
    _con_menu.lock_floor_button.select(locomotion.lock_to_floor)
    _con_menu.select_widget_by_name("lin_speed_slider", locomotion.user_mov_speed)
    _con_menu.select_widget_by_name("rot_speed_slider", locomotion.user_rot_speed)
    _con_menu.select_widget_by_name("teleport_mode_button")


def _start():
    global _con_menu, _ray, _status_label, _tick_timer, _hide_timer, _started, _gui_root
    if _started:
        return
    root = Gui.VR.guiRoot()
    if root is None:
        return
    _gui_root = root
    _started = True

    _con_menu = menuCoin.mainCoinMenu()
    root.addChild(_con_menu.get_menu_scenegraph())

    _ray = pickingRay()
    root.addChild(_ray.get_scenegraph())

    _status_label = menuCoin.labelWidget("label", "Pick teleport destination", 0.2)
    _status_label.set_location(SbVec3f(-0.1, 0.0, 0.0), SbRotation())
    root.addChild(_status_label.get_scenegraph())

    _read_preferences()

    _hide_timer = QTimer()
    _hide_timer.setSingleShot(True)
    _hide_timer.timeout.connect(_hide_menu)

    _tick_timer = QTimer()
    _tick_timer.setInterval(30)
    _tick_timer.timeout.connect(_tick)
    _tick_timer.start()

    Gui.VR.addEventHandler(_on_trigger_pressed, event="trigger_pressed",
                           priority=INTERNAL_PRIORITY)
    Gui.VR.addEventHandler(_on_trigger_released, event="trigger_released",
                           priority=INTERNAL_PRIORITY)


def _hide_menu():
    if _con_menu is not None:
        _con_menu.hide_menu()
    locomotion.set_menu_visible(False)


def _stop():
    global _con_menu, _ray, _status_label, _tick_timer, _hide_timer, _started, _gui_root
    if not _started:
        return
    _started = False
    try:
        Gui.VR.removeEventHandler(_on_trigger_pressed)
        Gui.VR.removeEventHandler(_on_trigger_released)
    except ValueError:
        pass
    for t in (_tick_timer, _hide_timer):
        if t is not None:
            t.stop()
    _tick_timer = None
    _hide_timer = None
    if _gui_root is not None:
        if _con_menu is not None:
            _gui_root.removeChild(_con_menu.get_menu_scenegraph())
        if _ray is not None:
            _gui_root.removeChild(_ray.get_scenegraph())
        if _status_label is not None:
            _gui_root.removeChild(_status_label.get_scenegraph())
    _con_menu = None
    _ray = None
    _status_label = None
    _gui_root = None
    locomotion.set_menu_visible(False)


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
