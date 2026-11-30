# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

set(VR_Scripts
    Init.py
    README.md
    locomotion.py
    menu.py
    menus.py
)

if(BUILD_GUI)
    list(APPEND VR_Scripts InitGui.py)
endif(BUILD_GUI)

add_custom_target(VRScripts ALL
        SOURCES ${VR_Scripts}
        )

fc_target_copy_resource(VRScripts
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_BINARY_DIR}/Mod/VR
        ${VR_Scripts})

INSTALL(
    FILES
        ${VR_Scripts}
    DESTINATION
        Mod/VR
)
