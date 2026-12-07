# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.
# Ported from freecad-xr-workbench (previewCoin.py, (c) 2024-2025 Adrian
# Przekwas, LGPL) to the built-in VR mode: geometry preview for the line/cube
# builders and the semi-transparent working plane. All coordinates here are
# in scene (XR) space.

from pivy.coin import (SoSeparator, SoSwitch, SO_SWITCH_NONE, SO_SWITCH_ALL,
                       SoVertexProperty, SoLineSet, SoPointSet, SoPickStyle,
                       SoMaterial, SoCoordinate3, SoIndexedFaceSet,
                       SO_END_FACE_INDEX, SoTransform, SbVec3f, SbRotation)

from menu import labelWidget


class coinPreview:
    def __init__(self):
        self.prev_sep = SoSeparator()

        self.draw_prev_switch = SoSwitch()
        self.draw_prev_switch.whichChild = SO_SWITCH_NONE

        self.working_plane_switch = SoSwitch()
        self.working_plane_switch.whichChild = SO_SWITCH_NONE
        # separate working plane to not pollute other nodes with its material
        self.working_plane_sep = SoSeparator()
        self.working_plane_switch.addChild(self.working_plane_sep)

        self.line_labels_switch = SoSwitch()
        self.line_labels_switch.whichChild = SO_SWITCH_NONE
        self.line_labels_sep = SoSeparator()
        self.line_labels_switch.addChild(self.line_labels_sep)
        # labels should be moved slightly towards user to avoid intersection
        # with solids being edited
        labels_transf = SoTransform()
        labels_transf.translation.setValue(SbVec3f(0, 0, 0.2))
        self.line_labels_sep.addChild(labels_transf)

        self.feature_labels_switch = SoSwitch()
        self.feature_labels_switch.whichChild = SO_SWITCH_NONE

        self.prev_sep.addChild(self.draw_prev_switch)
        self.prev_sep.addChild(self.line_labels_switch)
        self.prev_sep.addChild(self.feature_labels_switch)
        # render WP last, as it is transparent
        self.prev_sep.addChild(self.working_plane_switch)

        # one separator contains objects that can be picked (for snap)
        # other one unpickable objects, only for visualisation
        self.not_pick_sep = SoSeparator()
        unpickable = SoPickStyle()
        unpickable.style = SoPickStyle.UNPICKABLE
        self.not_pick_sep.addChild(unpickable)
        self.pline_vtxs = SoVertexProperty()
        self.polyline = SoLineSet()
        self.pline_vtxs.vertex.set1Value(0, 0, 0, 0)
        self.pline_vtxs.vertex.set1Value(1, 0, 0, 0)
        self.polyline.vertexProperty = self.pline_vtxs
        self.not_pick_sep.addChild(self.polyline)

        self.pick_sep = SoSeparator()
        pickable = SoPickStyle()
        pickable.style = SoPickStyle.SHAPE
        self.pick_sep.addChild(pickable)
        self.pnt_vtxs = SoVertexProperty()
        self.pnts = SoPointSet()
        self.pnt_vtxs.vertex.set1Value(0, 0, 0, 0)
        self.pnts.vertexProperty = self.pnt_vtxs
        self.pick_sep.addChild(self.pnts)

        self.draw_prev_switch.addChild(self.not_pick_sep)
        self.draw_prev_switch.addChild(self.pick_sep)

        self.point_counter = 0

        # half-transparent working plane implementation
        self.plane_transform = SoTransform()
        self.working_plane_sep.addChild(self.plane_transform)
        self.plane_pickable = SoPickStyle()
        self.plane_pickable.style = SoPickStyle.SHAPE
        self.working_plane_sep.addChild(self.plane_pickable)
        material = SoMaterial()
        material.diffuseColor.setValue(0.0, 0.0, 1.0)
        material.transparency.setValue(0.5)
        self.working_plane_sep.addChild(material)

        coords = SoCoordinate3()
        coords.point.set1Value(0, -10.0, -10.0, 0.0)
        coords.point.set1Value(1, 10.0, -10.0, 0.0)
        coords.point.set1Value(2, 10.0, 10.0, 0.0)
        coords.point.set1Value(3, -10.0, 10.0, 0.0)
        self.working_plane_sep.addChild(coords)

        faceSet = SoIndexedFaceSet()
        faceSet.coordIndex.setValues(0, 5, [0, 1, 2, 3, SO_END_FACE_INDEX])
        self.working_plane_sep.addChild(faceSet)

        # accounting world transformation (artificial movement), for labels
        # facing the user
        self.hmdrot_glob = SbRotation()
        self.hmdpos_glob = SbVec3f()

        # show line vertices coordinates and line length
        self.coord_label = labelWidget(text="(0.00, 0.00, 0.00)", scale=0.005)
        self.line_labels_sep.addChild(self.coord_label.get_scenegraph())

        self.length_label = labelWidget(text="L=0.00", scale=0.005)
        self.line_labels_sep.addChild(self.length_label.get_scenegraph())

        # reuse the length label as a feature label
        self.feature_labels_switch.addChild(self.length_label.get_scenegraph())

    def get_scenegraph(self):
        return self.prev_sep

    def transform_all(self, delta):
        """Re-anchor all stored geometry when the world transform changes.
        delta maps old stage coords -> new stage coords (W_new * W_old^-1);
        the preview lives in stage space but must stay glued to the world."""
        import FreeCAD as App
        for prop in (self.pline_vtxs, self.pnt_vtxs):
            n = prop.vertex.getNum()
            for i in range(n):
                v = prop.vertex[i]
                nv = delta.multVec(App.Vector(v[0], v[1], v[2]))
                prop.vertex.set1Value(i, nv.x, nv.y, nv.z)
        t = self.plane_transform.translation.getValue()
        nt = delta.multVec(App.Vector(t[0], t[1], t[2]))
        self.plane_transform.translation.setValue(SbVec3f(nt.x, nt.y, nt.z))
        import math
        ax, ang = self.plane_transform.rotation.getValue().getAxisAngle()  # (SbVec3f, radians)
        old_rot = App.Rotation(App.Vector(ax[0], ax[1], ax[2]), math.degrees(ang))
        nr = delta.Rotation.multiply(old_rot)
        self.plane_transform.rotation.setValue(SbRotation(nr.Q))

    def update_hmd(self, hmd_rot, hmd_pos):
        """hmd_rot/hmd_pos: head pose in scene space (world transform applied)."""
        self.hmdrot_glob = hmd_rot
        self.hmdpos_glob = hmd_pos

    def update_coord_label(self, vec):
        self.coord_label.set_text(
            f'({vec[0]:.2f}' + ', ' + f'{vec[1]:.2f}' + ', ' + f'{vec[2]:.2f})')

    def update_length_label(self, vec_len, prefix="L="):
        self.length_label.set_text(f'{prefix}{vec_len:.2f}')

    def get_vertex_pair_pos(self):
        # location of last two vertices: start and end of current edge
        if self.pline_vtxs:
            count = self.pline_vtxs.vertex.getNum()
            return self.pline_vtxs.vertex[count - 2], self.pline_vtxs.vertex[count - 1]
        return None

    def clean_polyline_preview(self):
        self.draw_prev_switch.whichChild = SO_SWITCH_NONE
        self.line_labels_switch.whichChild = SO_SWITCH_NONE
        self.feature_labels_switch.whichChild = SO_SWITCH_NONE
        self.pline_vtxs.vertex.deleteValues(2)  # do not delete first 2 vertices
        self.pnt_vtxs.vertex.deleteValues(1)
        self.point_counter = 0

    def clean_feature_preview(self):
        self.feature_labels_switch.whichChild = SO_SWITCH_NONE

    def add_polyline(self, vec):
        self.pline_vtxs.vertex.set1Value(0, vec)
        self.pline_vtxs.vertex.set1Value(1, vec)
        self.pnt_vtxs.vertex.set1Value(0, vec)
        self.point_counter = 2
        self.draw_prev_switch.whichChild = SO_SWITCH_ALL
        self.line_labels_switch.whichChild = SO_SWITCH_ALL

    def add_polyline_node(self, vec):
        if self.point_counter:
            self.pline_vtxs.vertex.set1Value(self.point_counter, vec)
            self.pnt_vtxs.vertex.set1Value(self.point_counter - 1, vec)
            self.point_counter += 1
        else:
            self.add_polyline(vec)

    def move_last_polyline_node(self, vec):
        if self.pline_vtxs:
            count = self.pline_vtxs.vertex.getNum()
            self.pline_vtxs.vertex.set1Value(count - 1, vec)
            # label near to the vertex
            self.coord_label.set_location(vec, self.hmdrot_glob)
            old_vec = self.pline_vtxs.vertex[count - 2]
            self.length_label.set_location(
                ((vec + old_vec) / 2), self.hmdrot_glob)

    def show_working_plane(self):
        self.working_plane_switch.whichChild = SO_SWITCH_ALL

    def hide_working_plane(self):
        self.working_plane_switch.whichChild = SO_SWITCH_NONE

    def toggle_working_plane(self):
        if self.working_plane_switch.whichChild.getValue() == SO_SWITCH_NONE:
            self.working_plane_switch.whichChild = SO_SWITCH_ALL
        else:
            self.working_plane_switch.whichChild = SO_SWITCH_NONE

    def update_working_plane(self, pos, rot):
        self.plane_transform.translation.setValue(pos)
        self.plane_transform.rotation.setValue(rot)

    def make_plane_pickable(self, pickable):
        if pickable:
            self.plane_pickable.style = SoPickStyle.SHAPE
        else:
            self.plane_pickable.style = SoPickStyle.UNPICKABLE

    def set_feature_label(self, edit_mode_name, length, i_sec_xr):
        # label for pads/pockets
        self.feature_labels_switch.whichChild = SO_SWITCH_ALL
        if edit_mode_name == "PAD":
            self.update_length_label(length, "Pad L=")
        if edit_mode_name == "POCKET":
            self.update_length_label(length, "Pocket L=")
        # place label 3/4 between user head and feature
        self.length_label.set_location(
            ((3 * i_sec_xr + self.hmdpos_glob) / 4), self.hmdrot_glob)
