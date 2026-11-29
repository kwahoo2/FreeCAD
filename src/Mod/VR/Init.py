# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""VR module (built-in OpenXR support).

The performance-critical parts of VR (per-frame action synchronization,
pose location and rendering) live in C++ (src/Gui/CoinXRWidget.*).
This module hosts the Python side: movement logic, menus, document
interaction. The input state is read through the FreeCADGui.VR binding:

    import FreeCADGui as Gui
    if Gui.VR.isActive():
        head = Gui.VR.headPose()
        left = Gui.VR.controllerState(0)
        events = Gui.VR.pollEvents()

Names deliberately avoid "xr" so they do not clash with the pyopenxr
module.
"""
