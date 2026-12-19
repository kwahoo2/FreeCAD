# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""VR menu system glue for the built-in VR mode (Mod/VR).

Ported from freecad-xr-workbench (commonXR.py check_menu_selection /
process_menu_selection). The main menu scenegraph is attached to the GUI root
of the XR scene (Gui.VR.guiRoot()) and is operated with the primary (left)
controller trigger:

  - trigger_pressed on the primary hand: show the menu at the controller
    pose and show the picking ray
  - while the trigger is held: the ray visually tracks the hovered widget
  - trigger_released: pick the widget under the ray and process it, then
    hide the ray and the menu (after a short delay)

The edit menu (document interaction actions, see interaction.py SELECT_MODE)
is created here and handed over to interaction.py.

All of this goes through the Gui.VR event handlers at INTERNAL_PRIORITY, so
user scripts (default priority 0) can steal any of these events.
"""

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer

from pivy.coin import SbVec3f, SbRotation, SoRayPickAction, SbViewportRegion

import menu as menuCoin
import locomotion
import interaction
from interaction import pickingRay

PRIMARY_HAND = locomotion.PRIMARY_HAND
INTERNAL_PRIORITY = locomotion.INTERNAL_PRIORITY

NEAR_PLANE = 0.01
FAR_PLANE = 10000.0
VP_REG = SbViewportRegion(1024, 1024)

PREF_PATH = "User parameter:BaseApp/Preferences/Mod/VR"


def _prefs():
    return App.ParamGet(PREF_PATH)


# --- menu controller ---------------------------------------------------------

_con_menu = None       # menuCoin.mainCoinMenu
_edit_menu = None      # menuCoin.editCoinMenu
_ray = None            # interaction.pickingRay for the primary hand
_tick_timer = None
_hide_timer = None     # single shot, hides the main menu after a selection
_watcher = None
_started = False
_gui_root = None


def menu_visible():
    return _con_menu is not None and not _con_menu.is_hidden()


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
        pose = interaction.controller_scene_pose(hand)
        if pose is not None:
            pos, rot = pose
            _con_menu.update_location(SbVec3f(pos.x, pos.y, pos.z), SbRotation(rot.Q))
    if _hide_timer is not None:
        _hide_timer.stop()
    _con_menu.show_menu()
    locomotion.set_menu_visible(True)
    _ray.show()
    interaction.notify_menu_opened()
    return True  # consume: the primary trigger is dedicated to the menu


def _on_trigger_released(name, hand):
    if hand != PRIMARY_HAND:
        return False
    if _con_menu.is_hidden():
        return True  # no menu open: nothing to pick, still consume the event
    origin, direction = interaction.ray_from_controller(hand)
    if origin is not None:
        picked, tail, tex, point = _pick(_con_menu.get_menu_scenegraph(), origin, direction)
        if picked is not None:
            widget = _con_menu.find_picked_widget(tail, tex, point)
            _process_menu_selection(widget)
            _ray.update(origin, direction, SbVec3f(*point))
        else:
            _ray.update(origin, direction)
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
            origin, direction = interaction.ray_from_controller(PRIMARY_HAND)
            if origin is not None:
                picked, tail, tex, point = _pick(
                    _con_menu.get_menu_scenegraph(), origin, direction)
                if picked is not None:
                    _ray.update(origin, direction, SbVec3f(*point))
                else:
                    _ray.update(origin, direction)


def _notify_menu_content_changed():
    # async renderer: re-extract the menu scenegraphs (colors/slider bar/text);
    # no-op in the standard Coin renderer
    try:
        Gui.VR.menuContentChanged()
    except Exception:
        pass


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
    elif name == "scale_slider":
        # slider value 0.1 = 0.001 = real scale (mm -> m), workbench convention
        sf = widget.value / 100
        try:
            Gui.VR.setModelScale(sf)
        except Exception:
            pass
    elif name == "scale_reset_button":
        sf = 0.001
        try:
            Gui.VR.setModelScale(sf)
        except Exception:
            pass
        _con_menu.select_widget_by_name("scale_slider", sf * 100)
        _con_menu.scale_reset_button.select(False)
    elif name == "teleport_mode_button":
        interaction.set_mode(interaction.InteractMode.TELEPORT)
        interaction.set_status("Pick teleport destination")
    elif name == "line_builder_button":
        interaction.set_mode(interaction.InteractMode.LINE_BUILDER)
        docInter = __import__("docinteraction")
        docInter.set_mode(docInter.BuilderMode.LINE_BUILDER)
        interaction.set_status("Line/Face builder")
    elif name == "cube_builder_button":
        interaction.set_mode(interaction.InteractMode.CUBE_BUILDER)
        docInter = __import__("docinteraction")
        docInter.set_mode(docInter.BuilderMode.CUBE_BUILDER)
        interaction.set_status("Click and drag for Cube building")
    elif name == "working_plane_button":
        interaction.set_mode(interaction.InteractMode.WORKING_PLANE)
        interaction.set_status("Set working plane")
        if interaction._geo_prev is not None:
            interaction._geo_prev.show_working_plane()
    elif name == "pick_sel_button":
        interaction.set_mode(interaction.InteractMode.SELECT_MODE)
        interaction.set_status("Select/Edit mode")
    elif name == "pick_drag_button":
        interaction.set_mode(interaction.InteractMode.DRAG_MODE)
        interaction.set_status("Pick element for dragging")
    elif name == "toggle_plane_button":
        if interaction._geo_prev is not None:
            interaction._geo_prev.toggle_working_plane()
        _con_menu.toggle_plane_button.select(False)
    elif name == "toggle_overlay_button":
        import qtwidgets
        qtwidgets.toggle_all()
        _con_menu.toggle_overlay_button.select(False)
    elif name == "close_button":
        _con_menu.hide_menu()
        locomotion.set_menu_visible(False)
        _con_menu.close_button.select(False)
    _notify_menu_content_changed()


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
    # scale slider shows the current workplace scale (0.1 = 0.001 = real scale)
    try:
        _con_menu.select_widget_by_name("scale_slider", Gui.VR.modelScale() * 100)
    except Exception:
        _con_menu.select_widget_by_name("scale_slider", 0.1)
    _con_menu.select_widget_by_name("teleport_mode_button")
    _notify_menu_content_changed()


def _start():
    global _con_menu, _edit_menu, _ray, _tick_timer, _hide_timer, _started, _gui_root
    if _started:
        return
    root = Gui.VR.guiRoot()
    if root is None:
        return
    _gui_root = root
    _started = True

    _con_menu = menuCoin.mainCoinMenu()
    root.addChild(_con_menu.get_menu_scenegraph())

    _edit_menu = menuCoin.editCoinMenu()
    root.addChild(_edit_menu.get_menu_scenegraph())
    interaction.attach_edit_menu(_edit_menu)

    _ray = pickingRay()
    root.addChild(_ray.get_scenegraph())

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
    global _con_menu, _edit_menu, _ray, _tick_timer, _hide_timer, _started, _gui_root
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
        if _edit_menu is not None:
            _gui_root.removeChild(_edit_menu.get_menu_scenegraph())
        if _ray is not None:
            _gui_root.removeChild(_ray.get_scenegraph())
    _con_menu = None
    _edit_menu = None
    _ray = None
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
