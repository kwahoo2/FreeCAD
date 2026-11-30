# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""Qt dock widgets (tree view, task panel) as overlays in the VR scene.

The expensive part -- rendering the widget into a GL texture -- happens in
C++ (src/Gui/VRQtOverlay.cpp, exposed via Gui.VR.overlay*): the widget is
rasterized with QPainter on a QOpenGLPaintDevice into an FBO (throttled to
~10 Hz, only while visible) and drawn as a posed, depth-tested quad per eye.
This module only positions the quads (glued to the primary controller, like
in freecad-xr-workbench), picks them with the secondary controller ray
(Gui.VR.overlayPick) and projects clicks back into Qt mouse events.
"""

import time

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer, QPoint, QPointF, Qt
    from PySide6.QtGui import QMouseEvent
    from PySide6.QtWidgets import QApplication, QDockWidget, QWidget, QAbstractItemView
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer, QPoint, Qt
    from PySide2.QtGui import QMouseEvent
    from PySide2.QtWidgets import QApplication, QDockWidget, QWidget, QAbstractItemView

import interaction

PRIMARY_HAND = interaction.PRIMARY_HAND
SECONDARY_HAND = interaction.SECONDARY_HAND

# candidate dock objectNames -> offset relative to the primary controller
# (widgets glued to the left hand). Placed side by side so that each widget
# always has an uncovered fragment (hover/clicks only go to the topmost hit).
# The tree view dock is called "Model" in current FreeCAD ("Tree view" is its
# inner widget).
DOCK_SPECS = [
    (("Tree view", "Model"), (0.0, 0.2, -0.5)),
    (("Tasks",), (0.5, -0.2, -0.5)),
]

HOVER_Z = 0.02  # move the hovered widget slightly closer to the user

_overlays = []      # dicts: name, idx, widget, w, h, offset, visible, z_hover
_tick_timer = None
_watcher = None
_started = False
_prev_trig = 0.0
_dbl_click_time = 0.0


def _select_hover(origin, direction):
    """Return (overlay, uv) of the nearest visible overlay hit by the ray,
    or None. Only the nearest hit is hovered/clicked, so an overlapped
    (covered) widget never receives hover."""
    hits = []
    for ov in _overlays:
        if not ov["visible"]:
            continue
        pick = Gui.VR.overlayPick(ov["idx"], origin, direction)
        if pick is None:
            continue
        point = pick["point"]
        dist = (App.Vector(origin[0], origin[1], origin[2]) - App.Vector(*point)).Length
        hits.append((dist, ov, pick["uv"]))
    if not hits:
        return None
    hits.sort(key=lambda h: h[0])
    return hits[0][1], hits[0][2]


def _tick():
    global _prev_trig
    if not Gui.VR.isActive():
        return
    if not _overlays:
        return

    # pose of the primary controller in scene space; overlays are glued to it
    pose = interaction.controller_scene_pose(PRIMARY_HAND)
    if pose is None:
        return
    con_pos, con_rot = pose

    # secondary controller ray for picking the overlays
    spose = interaction.controller_scene_pose(SECONDARY_HAND)
    origin, direction = interaction.ray_from_controller(SECONDARY_HAND)

    state = Gui.VR.controllerState(SECONDARY_HAND)
    trig = state["actions"].get("trigger", 0.0) if state else 0.0
    just_pressed = _prev_trig < 0.5 <= trig
    just_released = _prev_trig >= 0.5 > trig
    _prev_trig = trig

    global _dbl_click_time
    double_click = False
    if just_pressed and (time.monotonic() - _dbl_click_time) < 0.8:
        double_click = True
    if just_pressed:
        _dbl_click_time = time.monotonic()

    # hover/click only for the nearest (topmost, uncovered) hit along the ray
    hovered = _select_hover(origin, direction) if origin is not None else None
    for ov in _overlays:
        ov["z_hover"] = HOVER_Z if (hovered is not None and ov is hovered[0]) else 0.0

    for ov in _overlays:
        if not ov["visible"]:
            continue
        off = ov["offset"]
        local = con_rot.multVec(App.Vector(*off)) + App.Vector(0, 0, ov["z_hover"])
        pos = con_pos + local
        q = con_rot.Q
        Gui.VR.overlaySetPose(ov["idx"], (pos.x, pos.y, pos.z),
                              (q[0], q[1], q[2], q[3]), ov["w"], ov["h"])

    if hovered is not None and (just_pressed or just_released):
        ov, uv = hovered
        _project_click(ov, uv, just_pressed, just_released, double_click)


def _project_click(ov, uv, pressed, released, double_click):
    """Send a Qt mouse event at the picked texture position (ported from the
    workbench's qtWidgetRender.project_click)."""
    widget = ov["widget"]
    if widget is None:
        return
    s = widget.size()
    u, v = uv
    pos = QPoint(int(s.width() * u), int(s.height() * v))
    glo_pos = widget.mapToGlobal(pos)
    # popups (comboboxes) plus the main widget
    targets = [w for w in QApplication.topLevelWidgets()
               if w.isVisible() and w.windowType() == Qt.Popup]
    targets.append(widget)
    for w in targets:
        pos_on_w = w.mapFromGlobal(glo_pos)
        target = w.childAt(pos_on_w)
        if target is None:
            continue
        # item views receive mouse events on their viewport, not on the view itself
        if isinstance(target, QAbstractItemView):
            target = target.viewport()
        pos_on_target = target.mapFromGlobal(glo_pos)
        pf = QPointF(pos_on_target)
        if double_click and pressed:
            ev = QMouseEvent(QMouseEvent.MouseButtonDblClick, pf,
                             Qt.LeftButton, Qt.LeftButton, Qt.NoModifier)
        elif pressed:
            ev = QMouseEvent(QMouseEvent.MouseButtonPress, pf,
                             Qt.LeftButton, Qt.LeftButton, Qt.NoModifier)
        elif released:
            ev = QMouseEvent(QMouseEvent.MouseButtonRelease, pf,
                             Qt.LeftButton, Qt.LeftButton, Qt.NoModifier)
        else:
            return
        QApplication.sendEvent(target, ev)
        return


def toggle_all():
    """Show/hide all overlays (main menu 'Toggle Overlay' button)."""
    any_visible = any(ov["visible"] for ov in _overlays)
    for ov in _overlays:
        ov["visible"] = not any_visible
        Gui.VR.overlaySetVisible(ov["idx"], ov["visible"])


def any_visible():
    return any(ov["visible"] for ov in _overlays)


def _start():
    global _tick_timer, _started, _prev_trig
    if _started:
        return
    if not Gui.VR.isActive():
        return
    _started = True
    _prev_trig = 0.0
    mw = Gui.getMainWindow()
    for candidates, offset in DOCK_SPECS:
        idx = -1
        name = None
        for cand in candidates:
            idx = Gui.VR.overlayAdd(cand)
            if idx >= 0:
                name = cand
                break
        if idx < 0:
            continue
        dock = mw.findChild(QDockWidget, name)
        widget = dock.widget() if dock else mw.findChild(QWidget, name)
        if widget is None:
            continue
        _overlays.append({
            "name": name, "idx": idx, "widget": widget,
            "w": widget.size().width() * 0.001,
            "h": widget.size().height() * 0.001,
            "offset": offset, "visible": False, "z_hover": 0.0,
        })
    _tick_timer = QTimer()
    _tick_timer.setInterval(30)
    _tick_timer.timeout.connect(_tick)
    _tick_timer.start()


def _stop():
    global _tick_timer, _started
    if not _started:
        return
    _started = False
    if _tick_timer is not None:
        _tick_timer.stop()
        _tick_timer = None
    try:
        Gui.VR.overlayClear()
    except Exception:
        pass
    _overlays.clear()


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
