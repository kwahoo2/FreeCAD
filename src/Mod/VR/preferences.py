# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""VR preferences page (Edit -> Preferences -> VR).

Modeled on the freecad-xr-workbench preferences tab, minus the third-person
camera. The form is built in code so no .ui/.qrc resource is needed.
"""

import FreeCAD as App

PREF_PATH = "User parameter:BaseApp/Preferences/Mod/VR"


def preferences():
    return App.ParamGet(PREF_PATH)


MSAA_VALUES = [0, 2, 4, 8]


class VRPreferencesPage:
    def __init__(self, parent=None):
        from PySide6.QtWidgets import (QWidget, QVBoxLayout, QFormLayout, QSlider,
                                       QRadioButton, QCheckBox, QComboBox, QLabel,
                                       QButtonGroup, QHBoxLayout)
        from PySide6.QtCore import Qt

        self.form = QWidget(parent)
        lay = QVBoxLayout(self.form)
        form = QFormLayout()
        lay.addLayout(form)

        def slider(name, maximum=100):
            s = QSlider(Qt.Horizontal)
            s.setMaximum(maximum)
            setattr(self.form, name, s)
            return s

        form.addRow(QLabel("Linear movement speed"), slider("linearSpeedSlider"))
        form.addRow(QLabel("Rotational movement speed"), slider("rotSpeedSlider"))

        mov_box = QHBoxLayout()
        self.form.movArchRadioButton = QRadioButton("A&rch")
        self.form.movFreeRadioButton = QRadioButton("F&ree")
        self.form.movGroup = QButtonGroup(self.form)
        self.form.movGroup.addButton(self.form.movArchRadioButton)
        self.form.movGroup.addButton(self.form.movFreeRadioButton)
        mov_box.addWidget(self.form.movArchRadioButton)
        mov_box.addWidget(self.form.movFreeRadioButton)
        form.addRow(QLabel("Movement"), mov_box)

        self.form.lockFloorCheckBox = QCheckBox("Lock to floor")
        form.addRow(self.form.lockFloorCheckBox)

        form.addRow(QLabel("Ambient light intensity (%)"),
                    slider("ambiLiSlider"))
        form.addRow(QLabel("Directional light intensity (%)"),
                    slider("dirLiSlider"))

        self.form.msaaComboBox = QComboBox()
        self.form.msaaComboBox.addItems([str(v) for v in MSAA_VALUES])
        form.addRow(QLabel("MSAA samples (restart VR)"), self.form.msaaComboBox)

        self.form.mirrEnblCheckBox = QCheckBox("Mirror VR view on the flat screen")
        self.form.mirrEnblCheckBox.setChecked(True)
        form.addRow(self.form.mirrEnblCheckBox)

        # tri-state: unchecked = off, partially checked = auto (default:
        # on only when the XR runtime offers an AR blend mode), checked = force on
        self.form.arModeCheckBox = QCheckBox("AR mode (passthrough)")
        self.form.arModeCheckBox.setTristate(True)
        self.form.arModeCheckBox.setToolTip(
            "Auto (default): AR passthrough is enabled only when the XR runtime "
            "offers an AR blend mode (alpha blend or additive).\n"
            "Checked: force AR on (falls back to VR when unsupported).\n"
            "Unchecked: always plain VR.")
        form.addRow(self.form.arModeCheckBox)

    def saveSettings(self):
        pref = preferences()
        pref.SetInt("LinearSpeed", self.form.linearSpeedSlider.value())
        pref.SetInt("RotationalSpeed", self.form.rotSpeedSlider.value())
        if self.form.movArchRadioButton.isChecked():
            pref.SetString("Movement", "ARCH")
        else:
            pref.SetString("Movement", "FREE")
        pref.SetBool("LockToFloor", self.form.lockFloorCheckBox.isChecked())
        pref.SetInt("AmbientLightIntesity", self.form.ambiLiSlider.value())
        pref.SetInt("DirectionalLightIntesity", self.form.dirLiSlider.value())
        pref.SetInt("MSAA", MSAA_VALUES[self.form.msaaComboBox.currentIndex()])
        pref.SetBool("MirrorEnable", self.form.mirrEnblCheckBox.isChecked())
        ar_state = self.form.arModeCheckBox.checkState()
        from PySide6.QtCore import Qt
        pref.SetInt("AR_Mode", -1 if ar_state == Qt.PartiallyChecked
                    else (1 if ar_state == Qt.Checked else 0))

    def loadSettings(self):
        pref = preferences()
        self.form.linearSpeedSlider.setValue(pref.GetInt("LinearSpeed", 50))
        self.form.rotSpeedSlider.setValue(pref.GetInt("RotationalSpeed", 50))
        if pref.GetString("Movement", "FREE") == "ARCH":
            self.form.movArchRadioButton.setChecked(True)
        else:
            self.form.movFreeRadioButton.setChecked(True)
        self.form.lockFloorCheckBox.setChecked(pref.GetBool("LockToFloor", False))
        self.form.ambiLiSlider.setValue(
            pref.GetInt("AmbientLightIntesity", 40))
        self.form.dirLiSlider.setValue(
            pref.GetInt("DirectionalLightIntesity", 80))
        self.form.msaaComboBox.setCurrentIndex(
            MSAA_VALUES.index(pref.GetInt("MSAA", 8))
            if pref.GetInt("MSAA", 8) in MSAA_VALUES else 3)
        self.form.mirrEnblCheckBox.setChecked(pref.GetBool("MirrorEnable", True))
        from PySide6.QtCore import Qt
        ar_mode = pref.GetInt("AR_Mode", -1)
        self.form.arModeCheckBox.setCheckState(
            Qt.PartiallyChecked if ar_mode < 0
            else (Qt.Checked if ar_mode > 0 else Qt.Unchecked))
