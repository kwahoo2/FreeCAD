# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""Controller models in the built-in VR mode.

Ported from freecad-xr-workbench (controllerXR.py): the Inventor models in
Resources/controllers/*.iv are loaded with pivy and attached to the VR GUI
root (Gui.VR.guiRoot()); their pose is updated every tick from the
Gui.VR.controllerState() snapshot, in scene space (world transform applied).
The fallback cube gizmos of the C++ widget are hidden while the models are
shown (Gui.VR.setControllerGizmosVisible(False)).

Note on runtime-provided models: OpenXR has render-model extensions
(XR_EXT_interaction_render_model to map the active interaction profile to a
render model id, XR_EXT_render_model / XR_FB_render_model to load the glTF
asset), but Monado does not implement them (checked against its extension
support list), and Coin cannot parse glTF directly -- so the bundled .iv
models are used, same as in the workbench.
"""

import os

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer

from pivy.coin import SoInput, SoDB, SoSeparator, SoTransform, SbVec3f, SbRotation

import locomotion

_HANDS = 2
_MODELS = ("left_con.iv", "right_con.iv")

_model_seps = []      # SoSeparator per loaded model (attached to the GUI root)
_model_trans = []     # SoTransform per model (pose updated every tick)
_tick_timer = None
_watcher = None
_started = False
_gui_root = None


def _model_path(hand):
    return os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "Resources", "controllers", _MODELS[hand])


def _load_model(hand):
    path = _model_path(hand)
    if not os.path.exists(path):
        return None
    scene_input = SoInput()
    if not scene_input.openFile(path):
        return None
    node = SoDB.readAll(scene_input)
    scene_input.closeFile()
    return node


def _scene_pose(hand):
    """Controller pose in scene space, same math as the C++ gizmo
    (see locomotion.controller_scene_pose)."""
    return locomotion.controller_scene_pose(hand)


def _tick():
    if not Gui.VR.isActive():
        return
    for hand in range(min(_HANDS, len(_model_trans))):
        pose = _scene_pose(hand)
        if pose is None:
            continue
        pos, rot = pose
        _model_trans[hand].translation.setValue(SbVec3f(pos.x, pos.y, pos.z))
        _model_trans[hand].rotation.setValue(SbRotation(rot.Q))


def _start():
    global _tick_timer, _started, _gui_root
    if _started:
        return
    root = Gui.VR.guiRoot()
    if root is None:
        return
    _gui_root = root
    _started = True
    loaded = 0
    for hand in range(_HANDS):
        node = _load_model(hand)
        if node is None:
            continue
        sep = SoSeparator()
        trans = SoTransform()
        sep.addChild(trans)
        sep.addChild(node)
        root.addChild(sep)
        _model_seps.append(sep)
        _model_trans.append(trans)
        loaded += 1
    if loaded:
        # real models drawn: hide the fallback cube gizmos
        Gui.VR.setControllerGizmosVisible(False)
    _tick_timer = QTimer()
    _tick_timer.setInterval(20)  # 50 Hz pose updates
    _tick_timer.timeout.connect(_tick)
    _tick_timer.start()


def _stop():
    global _tick_timer, _started, _gui_root
    if not _started:
        return
    _started = False
    if _tick_timer is not None:
        _tick_timer.stop()
        _tick_timer = None
    if _gui_root is not None:
        for sep in _model_seps:
            _gui_root.removeChild(sep)
    _model_seps.clear()
    _model_trans.clear()
    _gui_root = None
    try:
        Gui.VR.setControllerGizmosVisible(True)
    except Exception:
        pass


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
