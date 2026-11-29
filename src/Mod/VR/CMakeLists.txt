# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

set(VR_Scripts
    Init.py
    README.md
)

if(BUILD_GUI)
    list(APPEND VR_Scripts InitGui.py)
endif(BUILD_GUI)

INSTALL(
    FILES
        ${VR_Scripts}
    DESTINATION
        Mod/VR
)
