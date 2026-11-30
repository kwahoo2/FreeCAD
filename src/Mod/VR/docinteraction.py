# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.
# Ported from freecad-xr-workbench (documentInteraction.py, (c) 2024-2025
# Adrian Przekwas, LGPL) to the built-in VR mode. All functions here work in
# document coordinates (millimeters); the scene<->doc conversion happens in
# interaction.py (the XR scene graph applies rotation X(-90deg) + scale 0.001,
# same as the workbench's doc_xr_transform).

import FreeCAD as App
import FreeCADGui as Gui
import Part
import Draft

try:
    import UtilsAssembly
    has_utils_assembly = True
except ImportError:
    print("UtilsAssembly not found, functionality will be limited")
    has_utils_assembly = False

from enum import Enum


class BuilderMode(Enum):
    NONE = 0
    LINE_BUILDER = 1
    CUBE_BUILDER = 2


builder_mode = BuilderMode.NONE

polyline_points = []

# last picked object dict
curr_sel = None
# last selected object
curr_obj = None
curr_draggable_obj = None
sel_pnt = App.Vector()  # selection point
obj_plac_at_sel = App.Placement()
draggable_obj_plac_at_sel = App.Placement()
con_plac_at_sel = App.Placement()

polyline_cnt = 0
cube_cnt = 0
# distance in mm where a point will be snapped to the first point of the
# polyline
eps = 1.0


def set_mode(mode):
    global builder_mode
    builder_mode = mode
    print("Builder mode:", builder_mode)


def finish_building():
    if (builder_mode == BuilderMode.LINE_BUILDER):
        add_polyline()
        global polyline_points
        polyline_points = []


def add_polyline():
    global polyline_cnt
    global polyline_points
    if (len(polyline_points) < 2):
        return
    doc = App.ActiveDocument
    if (len(polyline_points) == 2):
        polyline_name = 'Line' + str(polyline_cnt)
    else:
        polyline_name = 'Polyline' + str(polyline_cnt)
    polyline_cnt = polyline_cnt + 1
    start_point = polyline_points[0]
    end_point = polyline_points[-1]
    # if a new point is close to starting point of the polyline, use the starting point
    # location - useful for closing the polyline
    is_closed = False
    if (end_point.distanceToPoint(start_point) < eps):
        polyline_points[-1] = start_point
        is_closed = True
    polyline_points = adjust_coplanarity(polyline_points)
    polyline = Draft.make_wire(
        polyline_points,
        closed=is_closed,
        face=is_closed)
    polyline.Label = polyline_name
    recompute()


def add_polyline_point(pnt):
    # pnt is already in document coordinates
    global polyline_points
    polyline_points.append(pnt)
    print("Polyline point added", pnt, len(polyline_points))


def add_cube(placement):
    doc = App.ActiveDocument
    global cube_cnt
    cube_name = 'Cube' + str(cube_cnt)
    cube_cnt = cube_cnt + 1
    doc.addObject("Part::Box", cube_name)
    doc.getObject(cube_name).Placement = placement
    recompute()


def resize_cube(placement):
    doc = App.ActiveDocument
    cube_name = 'Cube' + str(cube_cnt - 1)
    cube = doc.getObject(cube_name)
    if cube:
        plac = cube.Placement
        p0 = plac.Base  # cube origin 0XYZ
        # vertex opposite to origin (diagonal) of the cube
        pnt = placement.Base
        vec = pnt - p0
        loc_x = (plac.Rotation * App.Vector(1, 0, 0))
        loc_y = (plac.Rotation * App.Vector(0, 1, 0))
        loc_z = (plac.Rotation * App.Vector(0, 0, 1))
        lx = loc_x * vec
        ly = loc_y * vec
        lz = loc_z * vec
        # if dragger in opposite dir, set dimension to 1mm, since negative is
        # not allowed
        cube.Length = lx if lx > 0 else 1
        cube.Width = ly if ly > 0 else 1
        cube.Height = lz if lz > 0 else 1


def select_object(con_plac, view, point_coords=None):
    """con_plac: controller placement in document coordinates (App.Placement)."""
    doc = App.ActiveDocument
    ray_axis = con_plac.Rotation.multVec(App.Vector(0, 0, 1))
    vec_start = con_plac.Base
    if point_coords:
        # overwrite direction, for picking lines and points
        # selecting them with a controller ray is almost impossible
        vec_dir = point_coords - vec_start
    else:
        vec_dir = -ray_axis
    # Document objects picking
    info = view.getObjectInfoRay(vec_start, vec_dir)
    if (info):
        sect_pt = info['PickedPoint']
        Gui.Selection.addSelection(
            info['Document'],
            info['Object'],
            info['Component'],
            sect_pt.x,
            sect_pt.y,
            sect_pt.z)
        global curr_sel, curr_obj, sel_pnt, curr_draggable_obj
        global con_plac_at_sel, obj_plac_at_sel, draggable_obj_plac_at_sel
        curr_sel = info
        curr_obj = doc.getObject(info['Object'])
        sel_pnt = sect_pt
        con_plac_at_sel = con_plac
        if hasattr(curr_obj, 'Placement'):
            obj_plac_at_sel = curr_obj.Placement
        print("XR selection: ", info)
        # find object that can be used for dragging (the highest level object
        # (could be Part, Body...), except AssemblyObject)
        parent = ''
        if 'ParentObject' in info:
            parent = info['ParentObject']
        p_obj = doc.getObject(parent)
        sub_n = ''
        if 'SubName' in info:
            sub_n = info['SubName']
        sub_obj = sub_n.split(".")
        # select body for current object
        parent_group = curr_obj.getParentGeoFeatureGroup()
        if parent_group and parent_group.TypeId == 'PartDesign::Body':
            Gui.ActiveDocument.ActiveView.setActiveObject(
                "pdbody", parent_group)
        else:
            # try find body in subname (eg. when body belongs to assembly)
            for s in sub_obj:
                o = doc.getObject(s)
                if o and o.TypeId == 'PartDesign::Body':
                    Gui.ActiveDocument.ActiveView.setActiveObject("pdbody", o)
                    break
        if p_obj:
            if p_obj.TypeId == 'Assembly::AssemblyObject':
                # find the first non-assembly object
                for s in sub_obj:
                    o = doc.getObject(s)
                    if o:
                        if o.TypeId != 'Assembly::AssemblyObject' and hasattr(
                                o, 'Placement'):
                            curr_draggable_obj = o
                            draggable_obj_plac_at_sel = o.Placement
                            return
            else:
                if hasattr(p_obj, 'Placement'):
                    curr_draggable_obj = p_obj
                    draggable_obj_plac_at_sel = p_obj.Placement
                else:
                    for s in sub_obj:
                        o = doc.getObject(s)
                        if o:
                            if hasattr(o, 'Placement'):
                                curr_draggable_obj = o
                                draggable_obj_plac_at_sel = o.Placement
                                return
        elif hasattr(curr_obj, 'Placement'):
            curr_draggable_obj = curr_obj
            draggable_obj_plac_at_sel = curr_obj.Placement


def clear_selection():
    Gui.Selection.clearSelection()
    global curr_sel, curr_obj, curr_draggable_obj
    curr_obj = None
    curr_sel = None
    curr_draggable_obj = None


def deselect_body():
    if get_active_body():
        Gui.ActiveDocument.ActiveView.setActiveObject("pdbody", None)


def get_selection_label():
    s = ""
    sub = ""
    body_label = ""
    selection = Gui.Selection.getSelectionEx()
    if len(selection):
        obj = selection[0].Object
        if obj:
            subs = selection[0].SubElementNames
            if len(subs):
                sub = subs[0]
            body = get_active_body()
            if body:
                body_label = body.Label
            s = "Sel: " + obj.Name + ", " + sub + " [Body: " + body_label + "]"
    return s


def drag_object(con_plac):
    """con_plac: controller placement in document coordinates."""
    old_obj_plac = draggable_obj_plac_at_sel
    old_con_plac = con_plac_at_sel
    # transformation between two controller poses
    plt_con = con_plac * old_con_plac.inverse()
    # the selected object's new placement
    draggable_obj_plac = plt_con * old_obj_plac
    if (curr_draggable_obj):
        curr_draggable_obj.Placement = draggable_obj_plac
        if has_utils_assembly:
            if UtilsAssembly.activeAssembly():
                UtilsAssembly.activeAssembly().solve()
    # the selection point's new location
    s_pnt = plt_con * sel_pnt
    return s_pnt


# finds normal of the face at the selection point


def find_normal_sel():
    selection = Gui.Selection.getSelectionEx()
    obj = selection[0].Object
    subs = selection[0].SubElementNames
    if not len(subs):
        return None
    sub = subs[0]
    if sub.startswith('Face'):
        face_index = int(sub.split('Face')[1])
        # FreeCAD face index starts at 1
        face = obj.Shape.Faces[face_index - 1]
        u, v = face.Surface.parameter(sel_pnt)
        normal = face.normalAt(u, v)
        return normal
    else:
        return None


def get_sel_vec():
    if (curr_sel):
        if (curr_sel['PickedPoint']):
            return curr_sel['PickedPoint']
    return None


def recompute():
    App.ActiveDocument.recompute()


# adjusts points that are very close to be coplanar to be coplanar
# useful for making faces from more than 3 points
def adjust_coplanarity(points, eps_dist=0.5):
    if len(points) < 4:
        return points

    adjusted_points = points[:3]  # first 3 points define the plane
    v1 = points[1] - points[0]
    v2 = points[2] - points[0]
    normal = v1.cross(v2)
    normal.normalize()

    for point in points[3:]:
        vector = point - points[0]
        distance = vector.dot(normal)
        if abs(distance) < eps_dist:
            adjusted_point = point - normal * distance
            adjusted_points.append(adjusted_point)
            print("Point:", point, "adjusted to:", adjusted_point)
        else:
            adjusted_points.append(point)

    return adjusted_points


# Tools available in the edit menu below

class EditMode(Enum):
    NONE = 0
    PAD = 1
    POCKET = 2


edit_mode = EditMode.NONE

initial_edit_plac = App.Placement()

curr_feature_obj = None
edit_sel_pnt = None
edit_started = False
length = 0


def get_active_body():
    return Gui.ActiveDocument.ActiveView.getActiveObject("pdbody")


def toggle_active_body_visibility():
    body = get_active_body()
    if body:
        body.ViewObject.Visibility = not body.ViewObject.Visibility


def update_edit_transf(con_plac):
    """con_plac: controller placement in document coordinates."""
    if not edit_sel_pnt:
        return
    old_con_plac = initial_edit_plac
    # transformation between two controller poses
    plt_con = con_plac * old_con_plac.inverse()
    # update original selection point location with controller transformation
    s_pnt = plt_con * edit_sel_pnt

    global length
    normal = find_normal_sel()
    if normal:
        # we assume the feature is extended in normal direction to selection
        length = s_pnt.distanceToPlane(edit_sel_pnt, normal)
    else:
        return
    if edit_mode == EditMode.PAD:
        if not curr_feature_obj:
            return
        if not curr_feature_obj.TypeId == 'PartDesign::Pad':
            return
    elif edit_mode == EditMode.POCKET:
        if not curr_feature_obj:
            return
        if not curr_feature_obj.TypeId == 'PartDesign::Pocket':
            return
    if (edit_mode == EditMode.PAD
            or edit_mode == EditMode.POCKET):
        curr_feature_obj.UseCustomVector = True
        # otherwise custom vector would produce wrong length in reality
        curr_feature_obj.AlongSketchNormal = True
        abs_length = abs(length)
        if abs_length < 0.1:  # avoid 0 length feature at the start of dragging
            abs_length = 0.1
        curr_feature_obj.Length = abs_length
        curr_feature_obj.Direction = normal
        if length > 0:
            curr_feature_obj.Reversed = False
        else:
            curr_feature_obj.Reversed = True
        recompute()

    return s_pnt


def set_start_edit(con_plac, view):
    """con_plac: controller placement in document coordinates."""
    doc = App.ActiveDocument
    ray_axis = con_plac.Rotation.multVec(App.Vector(0, 0, 1))
    vec_start = con_plac.Base
    vec_dir = -ray_axis
    info = view.getObjectInfoRay(vec_start, vec_dir)
    global edit_sel_pnt
    edit_sel_pnt = None
    if (info):
        edit_sel_pnt = info['PickedPoint']
    else:
        return
    global initial_edit_plac
    initial_edit_plac = con_plac
    global curr_feature_obj, curr_obj
    selection = Gui.Selection.getSelectionEx()
    curr_obj = selection[0].Object
    if not curr_obj:
        print("Pad failed, no object selected")
        return
    curr_feature_obj = None
    sub_objs = ['', ]
    if (curr_obj.TypeId == 'PartDesign::Pad'
            or curr_obj.TypeId == 'PartDesign::Pocket'):
        subs = selection[0].SubElementNames
        if len(subs):
            sub_objs = [subs[0], ]
    if edit_mode == EditMode.PAD:
        body = find_add_body()
        if not curr_obj:  # asking again, since adding obj to the Body might fail
            print(f"Pad failed, no object added to {body.Label}")
            return
        curr_feature_obj = body.newObject('PartDesign::Pad', 'Pad')
        curr_feature_obj.Profile = (curr_obj, sub_objs)
        curr_obj.ViewObject.Visibility = False
        curr_feature_obj.ViewObject.Visibility = True
    elif edit_mode == EditMode.POCKET:
        # subtractive feature cannot be first, so don't allow Body creation
        body = find_add_body(allow_creation=False)
        if not is_body_solid(body):
            print(f"Pocket failed, {body.Label} is not solid")
            return
        if not curr_obj:
            print("Pocket failed, no object selected")
            return
        add_obj_to_body(curr_obj, body)
        curr_feature_obj = body.newObject('PartDesign::Pocket', 'Pocket')
        curr_feature_obj.Profile = (curr_obj, sub_objs)
        curr_obj.ViewObject.Visibility = False
        curr_feature_obj.ViewObject.Visibility = True
    global edit_started
    edit_started = True


def set_finish_edit():
    global edit_started
    global edit_mode
    if edit_started:
        if (edit_mode == EditMode.PAD
                or edit_mode == EditMode.POCKET):
            global edit_sel_pnt
            edit_sel_pnt = None
            recompute()
        edit_started = False
        edit_mode = EditMode.NONE
        global curr_feature_obj, curr_obj
        curr_obj = None
        curr_feature_obj = None


def create_pad():
    global edit_mode
    edit_mode = EditMode.PAD


def create_pocket():
    global edit_mode
    edit_mode = EditMode.POCKET


def get_edit_info():
    return edit_mode, length


def create_body(add_obj=False):
    doc = App.ActiveDocument
    body = doc.addObject("PartDesign::Body", "Body")
    Gui.ActiveDocument.ActiveView.setActiveObject("pdbody", body)
    if add_obj and curr_obj:
        add_obj_to_body(curr_obj, body)
    return body


def delete_sel_obj():
    selection = Gui.Selection.getSelectionEx()
    if len(selection):
        obj = selection[0].Object
        doc = App.ActiveDocument
        print("Deleting object:", obj.Name)
        doc.removeObject(obj.Name)


# Checks if an object belongs to a body. If not, adds the object to the last
# selected body. If no body exists it creates one.


def find_add_body(allow_creation=True):
    if curr_obj:
        obj = curr_obj
        doc = App.ActiveDocument
    else:
        return None
    body = get_active_body()
    # create a body if not exists and make it active
    if not body:
        if not allow_creation:
            return None
        body = create_body()
    # check if object has a body parent already (do nothing then)
    parent_group = obj.getParentGeoFeatureGroup()
    if parent_group and parent_group.TypeId == 'PartDesign::Body':
        return body
    add_obj_to_body(obj, body)
    body.ViewObject.Visibility = True
    return body


def add_obj_to_body(obj, body):
    global curr_obj
    # special case for Draft Wires, since they are not treated as 2D objects anymore
    if obj.TypeId == 'Part::FeaturePython' and obj.Shape.ShapeType == 'Face':
        obj.Visibility = False
        obj.Placement = body.getGlobalPlacement().inverse() * obj.Placement
        obj = Draft.make_sketch(obj, autoconstraints=True)
        curr_obj = obj
        body.addObject(curr_obj)
        recompute()  # needed for update visibility of added sketch
    else:
        try:
            body.addObject(obj)
            obj.Placement = body.getGlobalPlacement().inverse() * obj.Placement
        except Exception:  # some objects, like Part objs cannot be added directly
            obj.adjustRelativeLinks(body)
            body.ViewObject.dropObject(obj, None, '', [])
            clear_selection()
        curr_obj = obj


# subtractive features require some solid to subtract from


def is_body_solid(body):
    if not body:
        return False
    try:
        if body.Shape.isValid() and body.Shape.Solids:
            return True
        else:
            return False
    except Part.OCCError:
        return False


def has_obj():
    return curr_obj
