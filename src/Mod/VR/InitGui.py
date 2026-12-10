# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""GUI init of the VR module.

The Python API for reading the VR controller state is the C++ singleton
FreeCADGui.VR (see src/Gui/VRSessionPy.cpp), e.g.:

    import FreeCADGui as Gui
    state = Gui.VR.controllerState(0)   # left controller
    state["actions"]["a"]                # generic action map: a, b, menu, squeeze, ...
    Gui.VR.pollEvents()                  # pending edge events

The higher-level logic (movement, menus, interaction) will live in this
module (Mod/VR) and consume that API.
"""

import FreeCADGui as Gui


def vr_active():
    """True while the built-in VR (FreeCAD-XR) view is running."""
    return bool(Gui.VR.isActive())


def controller_state(hand=0):
    """State dict of a controller (0 = left, 1 = right) or None if VR is off."""
    return Gui.VR.controllerState(hand)


def head_pose():
    """Head pose dict of the HMD or None if VR is off."""
    return Gui.VR.headPose()


def poll_events():
    """Pending VR input edge events, e.g. [('trigger_pressed', 0)].

    Events stolen (consumed) by an addEventHandler() callback are not queued here.
    """
    return Gui.VR.pollEvents()


def add_event_handler(fn, event=None, priority=0):
    """Register fn(name, hand) for VR input edge events, in priority order.

    If fn returns a truthy value, the event is consumed ("stolen"): lower-priority
    handlers and poll_events() do not see it. The internal Mod/VR logic should use
    a low priority (INTERNAL_PRIORITY) so user scripts can steal events from it.
    """
    return Gui.VR.addEventHandler(fn, event, priority)


INTERNAL_PRIORITY = -100  # internal Mod/VR handlers register with this priority


def _start_internal_logic():
    """Start the built-in VR logic: locomotion, teleport and the menu system.

    All input goes through the Python event handlers, so user scripts can
    steal any event by returning True from their handler.
    """
    import locomotion
    import menus
    import controllers
    import interaction
    import qtwidgets
    locomotion.start_watcher()
    interaction.start_watcher()
    menus.start_watcher()
    controllers.start_watcher()
    qtwidgets.start_watcher()


_start_internal_logic()


def _register_preferences():
    import preferences
    Gui.addPreferencePage(preferences.VRPreferencesPage, "VR")


_register_preferences()
