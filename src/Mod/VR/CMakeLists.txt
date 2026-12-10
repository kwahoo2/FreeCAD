# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

set(VR_Scripts
    Init.py
    README.md
    locomotion.py
    menu.py
    menus.py
    controllers.py
    interaction.py
    preferences.py
    docinteraction.py
    preview.py
    qtwidgets.py
)

# controller models (Inventor format), copied to the build tree like CAM's
# machine templates
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/Resources/controllers/
     DESTINATION ${CMAKE_BINARY_DIR}/Mod/VR/Resources/controllers
     FILES_MATCHING PATTERN "*.iv")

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

INSTALL(
    DIRECTORY
        Resources/
    DESTINATION
        Mod/VR/Resources
    FILES_MATCHING
        PATTERN "*.iv"
)
