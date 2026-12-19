# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.
# Ported from freecad-xr-workbench (menuCoin.py, (c) 2024-2025 Adrian Przekwas,
# LGPL) to the built-in VR mode.

"""Coin3D widgets and menus floating in the VR view.

Ported from the freecad-xr-workbench menuCoin.py. Widgets are pickable with
the controller ray: buttonWidget/sliderWidget expose their shape as the
picked "tail" node; sliders derive their value from the picked point's
position along the background quad (local X axis).
"""

from pivy.coin import SoSeparator
from pivy.coin import SoTransform, SoTranslation, SoScale
from pivy.coin import SbVec3f, SbRotation
from pivy.coin import SoSwitch, SoPickStyle, SO_SWITCH_NONE, SO_SWITCH_ALL
from pivy.coin import SoCoordinate3, SoFaceSet, SoText3
from pivy.coin import SoBaseColor, SbColor
from pivy.coin import SoDirectionalLight

import FreeCADGui as Gui

color_notsel = SbColor(0.5, 0.5, 0.5)
color_select = SbColor(0, 1, 0)


def _notify_menu_content_changed():
    """Async renderer: re-extract the menu scenegraphs so color/visibility
    changes become visible in VR; no-op in the standard Coin renderer."""
    try:
        Gui.VR.menuContentChanged()
    except Exception:
        pass


def make_quad(width, height):
    """A flat quad in the local XY plane, centered at the origin (replaces SoCube
    for menu widgets: cheaper to render and trivially extractable)."""
    coords = SoCoordinate3()
    coords.point.setValues(0, 4, [
        SbVec3f(-0.5 * width, -0.5 * height, 0),
        SbVec3f(0.5 * width, -0.5 * height, 0),
        SbVec3f(0.5 * width, 0.5 * height, 0),
        SbVec3f(-0.5 * width, 0.5 * height, 0),
    ])
    face = SoFaceSet()
    face.numVertices.setValue(4)
    return coords, face


def set_quad_size(coords, width, height):
    coords.point.setValues(0, 4, [
        SbVec3f(-0.5 * width, -0.5 * height, 0),
        SbVec3f(0.5 * width, -0.5 * height, 0),
        SbVec3f(0.5 * width, 0.5 * height, 0),
        SbVec3f(-0.5 * width, 0.5 * height, 0),
    ])


class buttonWidget:
    def __init__(self, name="", text="", radio_group=0, width=0.08):
        self.name = name
        self.radio_group = radio_group
        self.button_sep = SoSeparator()
        # per-button visibility switch: a hidden button is neither drawn
        # nor pickable
        self.vis_switch = SoSwitch()
        self.vis_switch.whichChild = SO_SWITCH_ALL
        self.button_sep.addChild(self.vis_switch)
        # location relative to hand
        self.relativ_loc = SoTransform()
        self.vis_switch.addChild(self.relativ_loc)
        self.button_color = SoBaseColor()
        self.button_color.rgb = color_notsel
        self.vis_switch.addChild(self.button_color)
        self.button_coords, self.button_shape = make_quad(width, 0.035)
        self.vis_switch.addChild(self.button_coords)
        self.vis_switch.addChild(self.button_shape)

        # everything after this will be not pickable
        # useful for excluding the button label from picking
        unpickable = SoPickStyle()
        unpickable.style = SoPickStyle.UNPICKABLE
        self.vis_switch.addChild(unpickable)
        text_rel_pos = SoTranslation()
        text_rel_pos.translation.setValue(SbVec3f(-0.4 * width, -0.007, 0.01))
        label = SoText3()
        text_scale = SoScale()
        text_scale.scaleFactor.setValue(SbVec3f(0.002, 0.002, 0.002))
        text_color = SoBaseColor()
        text_color.rgb = SbColor(1, 1, 1)
        self.vis_switch.addChild(text_color)
        label.string = text
        self.vis_switch.addChild(text_rel_pos)
        self.vis_switch.addChild(text_scale)
        self.vis_switch.addChild(label)

    def set_location(self, pos, rot):
        self.relativ_loc.translation = pos
        self.relativ_loc.rotation = rot

    def select(self, selected):
        if selected:
            self.button_color.rgb = color_select
        else:
            self.button_color.rgb = color_notsel

    def set_visible(self, visible):
        if visible:
            self.vis_switch.whichChild = SO_SWITCH_ALL
        else:
            self.vis_switch.whichChild = SO_SWITCH_NONE
            self.select(False)

    def get_scenegraph(self):
        return self.button_sep

    def get_widget_tail(self):
        return self.button_shape


class sliderWidget:
    def __init__(self, name="", text="", value=0.5, width=0.25):
        self.name = name
        self.value = value
        self.slider_sep = SoSeparator()
        self.relativ_loc = SoTransform()
        self.slider_sep.addChild(self.relativ_loc)
        self.back_color = SoBaseColor()
        self.back_color.rgb = SbColor(0.5, 0.5, 0.5)
        self.slider_sep.addChild(self.back_color)
        self.slider_width = width
        self.back_coords, self.back_shape = make_quad(self.slider_width, 0.035)
        self.slider_sep.addChild(self.back_coords)
        self.slider_sep.addChild(self.back_shape)

        # everything after this will be not pickable
        # useful for excluding the button label from picking
        unpickable = SoPickStyle()
        unpickable.style = SoPickStyle.UNPICKABLE
        self.slider_sep.addChild(unpickable)

        # moveable bar - unpickable (only background cube is pickable)
        # requires own separator, should not affect the text label
        bar_sep = SoSeparator()
        self.bar_rel_pos = SoTranslation()
        self.bar_rel_pos.translation.setValue(
            SbVec3f((value - 1) * 0.5 * self.slider_width, 0, 0.01))
        self.bar_coords, self.bar_shape = make_quad(self.slider_width * value, 0.025)
        bar_color = SoBaseColor()
        bar_color.rgb = SbColor(0, 1, 0)
        bar_sep.addChild(self.bar_rel_pos)
        bar_sep.addChild(bar_color)
        bar_sep.addChild(self.bar_coords)
        bar_sep.addChild(self.bar_shape)
        self.slider_sep.addChild(bar_sep)

        text_rel_pos = SoTranslation()
        text_rel_pos.translation.setValue(
            SbVec3f(-0.4 * self.slider_width, -0.007, 0.02))
        label = SoText3()
        text_scale = SoScale()
        text_scale.scaleFactor.setValue(SbVec3f(0.002, 0.002, 0.002))
        text_color = SoBaseColor()
        text_color.rgb = SbColor(1, 1, 1)
        self.slider_sep.addChild(text_color)
        label.string = text
        self.slider_sep.addChild(text_rel_pos)
        self.slider_sep.addChild(text_scale)
        self.slider_sep.addChild(label)

    def set_location(self, pos, rot):
        self.relativ_loc.translation = pos
        self.relativ_loc.rotation = rot

    def set_value(self, value):
        # value can be 0 - 1
        self.value = value
        self.bar_rel_pos.translation.setValue(
            SbVec3f((value - 1) * 0.5 * self.slider_width, 0, 0.01))
        set_quad_size(self.bar_coords, self.slider_width * value, 0.025)

    def get_scenegraph(self):
        return self.slider_sep

    def get_widget_tail(self):
        return self.back_shape


class labelWidget:
    def __init__(self, name="", text="", width=0.08, scale=0.002):
        self.name = name
        self.label_sep = SoSeparator()
        self.relativ_loc = SoTransform()
        self.label_sep.addChild(self.relativ_loc)

        # everything after this will be not pickable
        # useful for excluding the label label from picking
        unpickable = SoPickStyle()
        unpickable.style = SoPickStyle.UNPICKABLE
        self.label_sep.addChild(unpickable)
        text_rel_pos = SoTranslation()
        text_rel_pos.translation.setValue(SbVec3f(-0.4 * width, -0.007, 0.01))
        self.label = SoText3()
        text_scale = SoScale()
        text_scale.scaleFactor.setValue(SbVec3f(scale, scale, scale))
        text_color = SoBaseColor()
        text_color.rgb = SbColor(0, 0.2, 0)
        self.label_sep.addChild(text_color)
        self.label.string = text
        self.label_sep.addChild(text_scale)
        self.label_sep.addChild(self.label)

    def set_location(self, pos, rot):
        self.relativ_loc.translation = pos
        self.relativ_loc.rotation = rot

    def set_text(self, text):
        self.label.string = text

    def get_scenegraph(self):
        return self.label_sep

    def get_widget_tail(self):
        return None  # not required, since it is never picked


class coinMenu:
    def __init__(self, visible=False, name="VRMenu"):
        self.widget_list = []
        self._hover_widget = None   # button currently highlighted by the ray
        self._active_radio = None    # persistently selected radio-group button
        self.menu_sep = SoSeparator()
        # named so the async renderer can find the menu scenegraphs under the GUI root
        self.menu_sep.setName(name)
        self.menu_node = SoSwitch()
        if visible:
            self.menu_node.whichChild = SO_SWITCH_ALL
        else:
            self.menu_node.whichChild = SO_SWITCH_NONE
        self.menu_sep.addChild(self.menu_node)
        # location in the scene, set from the controller pose when shown
        self.location = SoTransform()
        self.menu_node.addChild(self.location)
        # for better menu visibility
        light = SoDirectionalLight()
        light.direction.setValue(-1, -1, -1)
        light.intensity.setValue(0.5)
        self.menu_node.addChild(light)

    def update_location(self, pos, rot):
        self.location.translation = pos
        self.location.rotation = rot

    def get_menu_scenegraph(self):
        return self.menu_sep

    def show_menu(self):
        self.menu_node.whichChild = SO_SWITCH_ALL
        # the async menu extraction respects switch states, so a visibility
        # change must trigger a re-extraction
        _notify_menu_content_changed()

    def hide_menu(self):
        self.menu_node.whichChild = SO_SWITCH_NONE
        _notify_menu_content_changed()

    def is_hidden(self):
        if (self.menu_node.whichChild.getValue() == SO_SWITCH_NONE):
            return True
        else:
            return False

    def _widget_local_point(self, widget, point):
        """Hit point in the widget's local frame: undo the menu location transform
        and the widget's relative location transform."""
        p = SbVec3f(point[0], point[1], point[2])
        loc_t = self.location.translation.getValue()
        loc_r = self.location.rotation.getValue()
        p = loc_r.inverse().multVec(p - loc_t)
        rel_t = widget.relativ_loc.translation.getValue()
        rel_r = widget.relativ_loc.rotation.getValue()
        p = rel_r.inverse().multVec(p - rel_t)
        return p

    def find_picked_widget(self, tail, coords, point=None):
        widget = None
        for w in self.widget_list:
            if (w.get_widget_tail() == tail):
                widget = w
        if isinstance(widget, buttonWidget):
            # buttons can be grouped in radio button groups
            # then all buttons have to be deselected except the picked one
            # radio group 0 means that button is independent
            radio_group = widget.radio_group
            if radio_group > 0:
                for w in self.widget_list:
                    if isinstance(w, buttonWidget):
                        if (w.radio_group == radio_group):
                            w.select(False)
                self._active_radio = widget
            widget.select(True)
        elif isinstance(widget, sliderWidget):
            # slider value = hit position along the background quad's local X axis
            # (SoRayPickAction reports no usable texture coords for SoFaceSet
            # quads, so the value is derived from the picked point)
            if point is not None:
                lp = self._widget_local_point(widget, point)
                u = (lp[0] + 0.5 * widget.slider_width) / widget.slider_width
                widget.set_value(min(1.0, max(0.0, u)))
            else:
                widget.set_value(coords[0])
        return widget

    def widget_by_tail(self, tail):
        """Side-effect-free widget lookup by picked tail node (no color/value
        changes, unlike find_picked_widget)."""
        for w in self.widget_list:
            if w.get_widget_tail() == tail:
                return w
        return None

    def set_hover(self, widget):
        """Highlight the button under the ray (hover feedback). Only buttonWidget
        gets a hover color; sliders are ignored. The persistent radio-group state
        is preserved: leaving a radio button restores its active/inactive color.
        Returns True when any color changed (the async renderer then needs
        menuContentChanged() to re-extract the menu batches)."""
        if widget is not None and not isinstance(widget, buttonWidget):
            widget = None
        if widget is self._hover_widget:
            return False
        old = self._hover_widget
        self._hover_widget = widget
        if old is not None:
            if old.radio_group > 0:
                old.select(old is self._active_radio)
            else:
                old.select(False)
        if widget is not None:
            widget.select(True)
        return True

    def select_widget_by_name(self, name, value=0):
        widget = None
        for w in self.widget_list:
            if (w.name == name):
                widget = w
        if isinstance(widget, buttonWidget):
            radio_group = widget.radio_group
            if radio_group > 0:
                for w in self.widget_list:
                    if isinstance(w, buttonWidget):
                        if (w.radio_group == radio_group):
                            w.select(False)
                self._active_radio = widget
            widget.select(True)
        elif isinstance(widget, sliderWidget):
            widget.set_value(value)

    def deselect_all_buttons(self):
        self._hover_widget = None
        self._active_radio = None
        for w in self.widget_list:
            if isinstance(w, buttonWidget):
                w.select(False)


# this is the main menu


class mainCoinMenu(coinMenu):
    def __init__(self, visible=False):
        super().__init__(visible, name="VRMenuMain")

        # buttons in radio group 1
        self.free_mov_button = buttonWidget("free_mov_button", "Free", 1)
        # set location relative to menu
        self.free_mov_button.set_location(
            SbVec3f(-0.05, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.free_mov_button)

        self.arch_mov_button = buttonWidget("arch_mov_button", "Arch", 1)
        self.arch_mov_button.set_location(
            SbVec3f(0.05, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.arch_mov_button)

        # (Arch-only) movement with floor detection
        self.lock_floor_button = buttonWidget(
            "lock_floor_button", "Lock To Floor", 0, 0.18)
        self.lock_floor_button.set_location(
            SbVec3f(0.0, 0.05, -0.3), SbRotation())
        self.widget_list.append(self.lock_floor_button)

        self.lin_speed_slider = sliderWidget(
            "lin_speed_slider", "Linear Speed")
        self.lin_speed_slider.set_location(
            SbVec3f(0.0, 0.15, -0.3), SbRotation())
        self.widget_list.append(self.lin_speed_slider)

        self.rot_speed_slider = sliderWidget(
            "rot_speed_slider", "Rotational Speed")
        self.rot_speed_slider.set_location(
            SbVec3f(0.0, 0.2, -0.3), SbRotation())
        self.widget_list.append(self.rot_speed_slider)

        # model scale (mm -> m): slider value 0.1 = 0.001 = real scale,
        # same convention as the freecad-xr workbench
        self.scale_slider = sliderWidget(
            "scale_slider", "Model Scale")
        self.scale_slider.set_location(
            SbVec3f(0.0, 0.25, -0.3), SbRotation())
        self.widget_list.append(self.scale_slider)

        self.scale_reset_button = buttonWidget(
            "scale_reset_button", "Reset Scale", 0, 0.2)
        self.scale_reset_button.set_location(
            SbVec3f(0.25, 0.25, -0.3), SbRotation())
        self.widget_list.append(self.scale_reset_button)

        # buttons in radio group 2 (interaction modes of the secondary hand)
        self.teleport_mode_button = buttonWidget(
            "teleport_mode_button", "Teleport Mode", 2, 0.2)
        self.teleport_mode_button.set_location(
            SbVec3f(0.25, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.teleport_mode_button)

        self.line_builder_button = buttonWidget(
            "line_builder_button", "Line Builder", 2, 0.2)
        self.line_builder_button.set_location(
            SbVec3f(0.25, 0.05, -0.3), SbRotation())
        self.widget_list.append(self.line_builder_button)

        self.cube_builder_button = buttonWidget(
            "cube_builder_button", "Cube Builder", 2, 0.2)
        self.cube_builder_button.set_location(
            SbVec3f(0.25, 0.0, -0.3), SbRotation())
        self.widget_list.append(self.cube_builder_button)

        self.working_plane_button = buttonWidget(
            "working_plane_button", "Working Plane", 2, 0.2)
        self.working_plane_button.set_location(
            SbVec3f(0.5, 0.05, -0.3), SbRotation())
        self.widget_list.append(self.working_plane_button)

        self.pick_sel_button = buttonWidget(
            "pick_sel_button", "Selection Mode", 2, 0.2)
        self.pick_sel_button.set_location(
            SbVec3f(0.25, -0.05, -0.3), SbRotation())
        self.widget_list.append(self.pick_sel_button)

        self.pick_drag_button = buttonWidget(
            "pick_drag_button", "Dragging Mode", 2, 0.2)
        self.pick_drag_button.set_location(
            SbVec3f(0.25, -0.1, -0.3), SbRotation())
        self.widget_list.append(self.pick_drag_button)

        # no radio group
        self.toggle_overlay_button = buttonWidget(
            "toggle_overlay_button", "Toggle Overlay", 0, 0.2)
        self.toggle_overlay_button.set_location(
            SbVec3f(0.5, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.toggle_overlay_button)

        self.toggle_plane_button = buttonWidget(
            "toggle_plane_button", "Toggle Plane", 0, 0.2)
        self.toggle_plane_button.set_location(
            SbVec3f(0.5, 0.0, -0.3), SbRotation())
        self.widget_list.append(self.toggle_plane_button)

        self.close_button = buttonWidget("close_button", "Close menu", 0, 0.2)
        self.close_button.set_location(
            SbVec3f(0.5, -0.05, -0.3), SbRotation())
        self.widget_list.append(self.close_button)

        # add Coin3D representation of every widget
        for w in self.widget_list:
            self.menu_node.addChild(w.get_scenegraph())


# this is the menu for editing objects (shown in SELECT_MODE)


class editCoinMenu(coinMenu):
    def __init__(self, visible=False):
        super().__init__(visible, name="VRMenuEdit")

        self.del_obj_button = buttonWidget(
            "del_obj_button", "Delete object", 0, 0.2)
        # set location relative to menu location
        self.del_obj_button.set_location(
            SbVec3f(-0.05, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.del_obj_button)

        self.new_body_button = buttonWidget(
            "new_body_button", "Create a body", 0, 0.2)
        self.new_body_button.set_location(
            SbVec3f(0.45, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.new_body_button)

        self.close_button = buttonWidget("close_button", "Close menu", 0, 0.2)
        self.close_button.set_location(
            SbVec3f(-0.05, 0.15, -0.3), SbRotation())
        self.widget_list.append(self.close_button)

        # buttons in radio group 1
        self.pad_button = buttonWidget("pad_button", "Pad", 1)
        self.pad_button.set_location(
            SbVec3f(0.15, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.pad_button)

        self.pocket_button = buttonWidget("pocket_button", "Pocket", 1)
        self.pocket_button.set_location(
            SbVec3f(0.25, 0.1, -0.3), SbRotation())
        self.widget_list.append(self.pocket_button)

        # no radio group
        self.toggle_body_vis_button = buttonWidget(
            "toggle_body_vis_button", "Toggle Body Vis", 0, 0.2)
        self.toggle_body_vis_button.set_location(
            SbVec3f(0.45, 0.15, -0.3), SbRotation())
        self.widget_list.append(self.toggle_body_vis_button)

        self.deselect_body_button = buttonWidget(
            "deselect_body_button", "Deselect Body", 0, 0.2)
        self.deselect_body_button.set_location(
            SbVec3f(0.45, 0.05, -0.3), SbRotation())
        self.widget_list.append(self.deselect_body_button)

        for w in self.widget_list:
            self.menu_node.addChild(w.get_scenegraph())

    def update_feature_buttons(self, can_pad, can_pocket):
        """Show Pad/Pocket only when the selection suits them."""
        self.pad_button.set_visible(can_pad)
        self.pocket_button.set_visible(can_pocket)
        _notify_menu_content_changed()
