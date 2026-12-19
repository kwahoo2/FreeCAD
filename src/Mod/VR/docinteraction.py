# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.
# Ported from freecad-xr-workbench (documentInteraction.py, (c) 2024-2025
# Adrian Przekwas, LGPL) to the built-in VR mode. All functions here work in
# document coordinates (millimeters); the scene<->doc conversion happens in
# interaction.py (the XR scene graph applies rotation X(-90deg) + model scale,
# same as the workbench's doc_xr_transform).

import math
import time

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
# Assembly solver dragging (drag mode): the assembly owning the dragged part,
# the Fixed-joint bundle root actually passed to dragPartToPlacement(), and
# the grab point in that root's local coordinates
drag_asm = None
drag_asm_plc = App.Placement()  # assembly -> world transform (non-identity for nested assemblies)
drag_root = None
grab_point_local = None
# world (point, unit axis) of the root's drive joint, used when the root's
# origin is locked onto the joint axis: the root is then rotated about that
# axis so the grab point follows the controller
drag_axis = None
# the drive joint itself (used to tell whether the root can also slide along
# the axis - joint types that allow translation: cylindrical/slider/screw/prismatic)
drag_joint = None
# world (point, unit axis) of the root's own non-Fixed joint - actuated first
# (rotation about it) so the grabbed part itself can turn on its joint
drag_self_axis = None
drag_self_joint = None
# True -> rotate the root about drag_axis; False -> position-steer the grab point
drag_rot = False


def _fixed_bundle_members(doc, asm, part):
    """All parts rigidly (Fixed-joint) connected to `part`, including `part`."""
    members = {part.Name: part}
    queue = [part]
    while queue:
        p = queue.pop(0)
        try:
            joints = asm.getJointsOfPart(p)
        except Exception:
            continue
        for j in joints:
            if getattr(j, 'JointType', '') != 'Fixed':
                continue
            for ref_name in ('Reference1', 'Reference2'):
                ref = getattr(j, ref_name, None)
                if not ref:
                    continue
                robj = ref[0]
                if isinstance(robj, str):
                    robj = doc.getObject(robj)
                if robj is not None and robj.Name not in members:
                    members[robj.Name] = robj
                    queue.append(robj)
    return list(members.values())


def _find_assembly_of(doc, obj):
    """The AssemblyObject whose Group contains obj (directly or via a nested
    container such as a Body), or None."""
    top = obj
    try:
        g = obj.getParentGeoFeatureGroup()
        while g is not None:
            top = g
            g = g.getParentGeoFeatureGroup()
    except Exception:
        pass
    for o in doc.Objects:
        if o.TypeId == 'Assembly::AssemblyObject' and hasattr(o, 'Group'):
            try:
                if obj in o.Group or top in o.Group:
                    return o
            except Exception:
                pass
    return None


def _ground_distances(doc, asm):
    """BFS distances (over non-Fixed joints) from all grounded parts."""
    dist = {}
    queue = []
    for o in doc.Objects:
        if _is_grounded(doc, o):
            dist[o.Name] = 0
            queue.append(o)
    while queue:
        p = queue.pop(0)
        try:
            joints = asm.getJointsOfPart(p)
        except Exception:
            continue
        for j in joints:
            if getattr(j, 'JointType', '') == 'Fixed':
                continue
            for r in _joint_refs(doc, j):
                if r is not None and r is not p and r.Name not in dist:
                    dist[r.Name] = dist[p.Name] + 1
                    queue.append(r)
    return dist


def _assembly_drag_root(doc, asm, part):
    """The part to hand to dragPartToPlacement(): within a Fixed-joint bundle the
    member that also has a non-Fixed joint, then walked along the chain away
    from the grounded side to the far leaf - so dragging any member of a chain
    moves its far end (e.g. the robot tip)."""
    best = part
    best_score = -1
    for m in _fixed_bundle_members(doc, asm, part):
        try:
            jts = asm.getJointsOfPart(m)
        except Exception:
            jts = []
        score = sum(1 for j in jts if getattr(j, 'JointType', '') != 'Fixed')
        if score > best_score:
            best_score = score
            best = m
    dist = _ground_distances(doc, asm)
    cur = best
    while True:
        nxt = None
        cur_d = dist.get(cur.Name, -1)
        try:
            joints = asm.getJointsOfPart(cur)
        except Exception:
            break
        for j in joints:
            if getattr(j, 'JointType', '') == 'Fixed':
                continue
            for r in _joint_refs(doc, j):
                if r is not None and r is not cur and dist.get(r.Name, -1) > cur_d:
                    if nxt is None or dist[r.Name] > dist[nxt.Name]:
                        nxt = r
        if nxt is None:
            break
        cur = nxt
    return cur


def _joint_axis_from_geometry(root, joint):
    """World (point, unit axis) of a revolute/cylindrical/screw joint, taken
    from the circular edge or cylindrical face referenced on `root` (more
    reliable than the joint's Placement1/2 conventions). None on failure."""
    try:
        for ref_name in ('Reference1', 'Reference2'):
            ref = getattr(joint, ref_name, None)
            if not ref:
                continue
            robj = ref[0]
            if isinstance(robj, str):
                robj = App.ActiveDocument.getObject(robj)
            if robj is not root:
                continue
            subs = ref[1] if len(ref) > 1 else []
            for sub in subs:
                if not isinstance(sub, str):
                    continue
                sub = sub.split('.')[-1]  # "Body006.Face8" -> "Face8"
                shape = getattr(root, 'Shape', None)
                if shape is None:
                    continue
                if sub.startswith('Edge'):
                    idx = int(sub[4:]) - 1
                    curve = shape.Edges[idx].Curve
                    if hasattr(curve, 'Axis'):
                        # edge curve geometry of a placed shape is already in
                        # global (document) coordinates - do not apply the
                        # placement again
                        c = curve.Center
                        return (App.Vector(c.x, c.y, c.z),
                                App.Vector(curve.Axis.x, curve.Axis.y, curve.Axis.z).normalize())
                elif sub.startswith('Face'):
                    idx = int(sub[4:]) - 1
                    surf = shape.Faces[idx].Surface
                    if hasattr(surf, 'Axis'):
                        c = surf.Center
                        return (root.Placement.multVec(App.Vector(c.x, c.y, c.z)),
                                root.Placement.Rotation.multVec(App.Vector(surf.Axis)))
    except Exception:
        pass
    return None


def _is_grounded(doc, obj):
    """True if obj has a GroundedJoint (locked to the world)."""
    for o in doc.Objects:
        pr = getattr(o, 'Proxy', None)
        if pr is not None and type(pr).__name__ == 'GroundedJoint':
            if getattr(o, 'ObjectToGround', None) is obj:
                return True
    return False


def _joint_refs(doc, j):
    refs = []
    for ref_name in ('Reference1', 'Reference2'):
        ref = getattr(j, ref_name, None)
        if ref:
            robj = ref[0]
            if isinstance(robj, str):
                robj = doc.getObject(robj)
            refs.append(robj)
    return refs


def _joint_axis(doc, part, j):
    ax = _joint_axis_from_geometry(part, j)
    if ax is not None:
        return ax
    refs = _joint_refs(doc, j)
    if len(refs) == 2 and part in refs:
        plc = getattr(j, 'Placement1' if refs[0] is part else 'Placement2', None)
        if plc is not None:
            jcs_world = part.Placement * plc
            return jcs_world.Base, jcs_world.Rotation.multVec(App.Vector(0, 0, 1))
    return None


def _drive_axis(doc, asm, root, max_depth=3):
    """World (point, unit axis) of a joint that fixes a rotation axis in the
    world: BFS from `root` over non-Fixed joints, first joint whose other side
    is grounded wins. Returns (axis, joint), both None if there is none
    nearby (position steering is used then)."""
    seen = {root.Name}
    queue = [(root, 0)]
    while queue:
        part, depth = queue.pop(0)
        if depth >= max_depth:
            continue
        try:
            joints = asm.getJointsOfPart(part)
        except Exception:
            continue
        for j in joints:
            if getattr(j, 'JointType', '') == 'Fixed':
                continue
            refs = _joint_refs(doc, j)
            if len(refs) != 2 or part not in refs:
                continue
            other = refs[0] if refs[1] is part else refs[1]
            if other is None:
                continue
            if _is_grounded(doc, other):
                # take the axis geometry from the grounded side's reference
                # (e.g. base.Edge18, hinge.Edge2) - it lies on the world-fixed axis
                ax = _joint_axis(doc, other, j)
                if ax is not None:
                    return ax, j
            if other.Name not in seen:
                seen.add(other.Name)
                queue.append((other, depth + 1))
    return None, None



def _own_joint_axis(doc, asm, root):
    """(axis, joint) of the root's own non-Fixed joint (the joint that
    actuates the root itself), axis taken from the root-side reference
    geometry. (None, None) if the root has no such joint."""
    try:
        joints = asm.getJointsOfPart(root)
    except Exception:
        return None, None
    for j in joints:
        if getattr(j, 'JointType', '') == 'Fixed':
            continue
        ax = _joint_axis_from_geometry(root, j)
        if ax is not None:
            return ax, j
    return None, None


def _axes_parallel(a, b, eps=0.999):
    if a is None or b is None:
        return False
    return abs(a[1].dot(b[1])) > eps


def _origin_on_axis(root, axis, eps=5.0):
    """True if the root's origin lies on the given world axis line (mm). Then
    position steering cannot move the origin sideways and the root must be
    rotated about the axis instead."""
    if axis is None:
        return False
    A, u = axis
    d = root.Placement.Base - A
    off = d - u * d.dot(u)
    return off.Length < eps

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
    return cube_name


def resize_cube(placement):
    _notify_scene_changed()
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
    _notify_scene_changed()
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
        if sect_pt.x != sect_pt.x or sect_pt.y != sect_pt.y or sect_pt.z != sect_pt.z:
            # NaN picked point (e.g. hit on a curve/axis): fall back to the
            # hit object's bounding box center in document coordinates
            hit_obj = doc.getObject(info['Object'])
            if hit_obj is not None and hasattr(hit_obj, 'Shape'):
                bb = hit_obj.Shape.BoundBox
                sect_pt = App.Vector((bb.XMin + bb.XMax) / 2,
                                     (bb.YMin + bb.YMax) / 2,
                                     (bb.ZMin + bb.ZMax) / 2)
        Gui.Selection.addSelection(
            info['Document'],
            info['Object'],
            info['Component'],
            sect_pt.x,
            sect_pt.y,
            sect_pt.z)
        global curr_sel, curr_obj, sel_pnt, curr_draggable_obj
        global con_plac_at_sel, obj_plac_at_sel, draggable_obj_plac_at_sel
        global drag_asm, drag_asm_plc, drag_root, grab_point_local, drag_axis, drag_joint, drag_self_axis, drag_self_joint, drag_rot
        drag_asm = None
        drag_asm_plc = App.Placement()
        drag_root = None
        grab_point_local = None
        drag_axis = None
        drag_joint = None
        drag_self_axis = None
        drag_self_joint = None
        drag_rot = False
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
                    if o and o.TypeId != 'Assembly::AssemblyObject' and hasattr(
                            o, 'Placement'):
                        curr_draggable_obj = o
                        draggable_obj_plac_at_sel = o.Placement
                        break
            else:
                if hasattr(p_obj, 'Placement'):
                    curr_draggable_obj = p_obj
                    draggable_obj_plac_at_sel = p_obj.Placement
                else:
                    for s in sub_obj:
                        o = doc.getObject(s)
                        if o and hasattr(o, 'Placement'):
                            curr_draggable_obj = o
                            draggable_obj_plac_at_sel = o.Placement
                            break
        elif hasattr(curr_obj, 'Placement'):
            curr_draggable_obj = curr_obj
            draggable_obj_plac_at_sel = curr_obj.Placement
        # if the draggable object is a part of an Assembly, drag it through the
        # assembly solver: use the Fixed-joint bundle root and the grab point
        # in that root's local coordinates
        if curr_draggable_obj is not None:
            asm = _find_assembly_of(doc, curr_draggable_obj)
            if asm is not None and hasattr(asm, 'dragPartToPlacement'):
                drag_asm = asm
                # part placements and solver targets are assembly-local; the
                # picked point is in world (document) coordinates
                drag_asm_plc = getattr(asm, 'Placement', App.Placement())
                sect_local = drag_asm_plc.inverse().multVec(sect_pt)
                drag_root = _assembly_drag_root(doc, asm, curr_draggable_obj)
                grab_point_local = drag_root.Placement.inverse().multVec(sect_local)
                drag_axis, drag_joint = _drive_axis(doc, asm, drag_root)
                drag_self_axis, drag_self_joint = _own_joint_axis(doc, asm, drag_root)
                # a grounded root is dragged by position. A root whose own
                # joint is translational and not parallel to the drive axis
                # (e.g. a vise rod) is handled by the slide/orbit branch even
                # if its origin slid off the drive axis; otherwise the origin
                # must be locked onto the drive axis for rotation steering
                jt0 = getattr(drag_self_joint, 'JointType', '') \
                    if drag_self_joint is not None else ''
                drag_rot = drag_axis is not None \
                    and not _is_grounded(doc, drag_root) \
                    and ((jt0 in ('Cylindrical', 'Slider', 'Screw', 'Prismatic')
                          and not _axes_parallel(drag_axis, drag_self_axis))
                         or _origin_on_axis(drag_root, drag_axis))


def clear_selection():
    Gui.Selection.clearSelection()
    cancel_edit_mode()
    global curr_sel, curr_obj, curr_draggable_obj, drag_asm, drag_asm_plc, drag_root, grab_point_local, drag_axis, drag_joint, drag_self_axis, drag_self_joint, drag_rot
    curr_obj = None
    curr_sel = None
    curr_draggable_obj = None
    drag_asm = None
    drag_asm_plc = App.Placement()
    drag_root = None
    grab_point_local = None
    drag_axis = None
    drag_joint = None
    drag_self_axis = None
    drag_self_joint = None
    drag_rot = False


def drag_edit_object_names():
    """Names of the objects drag_object() may move, for the async renderer's edit
    mode (they are drawn live from the Coin tree while dragged instead of being
    re-extracted every tick)."""
    names = []
    if drag_asm is not None:
        try:
            names = [o.Name for o in drag_asm.Group]
        except Exception:
            names = []
    if drag_root is not None and drag_root.Name not in names:
        names.append(drag_root.Name)
    if not names and curr_draggable_obj is not None:
        names.append(curr_draggable_obj.Name)
    if not names and curr_obj is not None:
        names.append(curr_obj.Name)
    return names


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
    _notify_scene_changed()
    """con_plac: controller placement in document coordinates."""
    old_obj_plac = draggable_obj_plac_at_sel
    old_con_plac = con_plac_at_sel
    # transformation between two controller poses
    plt_con = con_plac * old_con_plac.inverse()
    # if the dragged object belongs to an assembly, let the assembly solver move
    # the whole jointed chain: pull the grab point (doc coords) to where the
    # controller carries it; the solver snaps to the nearest feasible placement,
    # so controller motion that is not exactly along the joint arc still works
    if drag_asm is not None and drag_root is not None \
            and hasattr(drag_asm, 'dragPartToPlacement'):
        try:
            # grab point carried by the controller, in assembly-local coords
            tgt_pnt = drag_asm_plc.inverse().multVec(plt_con * sel_pnt)
            # if the root's own joint axis differs from the drive axis and the
            # own joint allows translation (e.g. a rod sliding through a
            # cross-hole), the drag is a slide along the own axis and/or an
            # orbit about the drive axis; position steering is skipped for
            # such roots: it would fight the joint and reset the part
            handled = False
            if drag_rot and drag_self_axis is not None \
                    and not _axes_parallel(drag_axis, drag_self_axis):
                jt1 = getattr(drag_self_joint, 'JointType', '') \
                    if drag_self_joint is not None else ''
                if jt1 in ('Cylindrical', 'Slider', 'Screw', 'Prismatic'):
                    # the root's own joint allows translation along an axis
                    # different from the drive axis (e.g. a rod sliding through
                    # a cross-hole). The grab-point motion is split into a
                    # slide along the own axis and an orbit about the drive
                    # axis; swinging the handle in a circle is an orbit, and
                    # the screw side then solves its own drive joint
                    A1, u1 = drag_self_axis
                    A, u = drag_axis
                    P = drag_root.Placement
                    g_world = P.multVec(grab_point_local)
                    v0 = g_world - A
                    v0 = v0 - u * v0.dot(u)
                    v1 = tgt_pnt - A
                    v1 = v1 - u * v1.dot(u)
                    n0 = v0.Length
                    n1 = v1.Length
                    theta = 0.0
                    if n0 > 1e-6 and n1 > 1e-6:
                        cos_t = max(-1.0, min(1.0, (v0 * v1) / (n0 * n1)))
                        sin_t = u.dot(v0.cross(v1)) / (n0 * n1)
                        theta = math.atan2(sin_t, cos_t)
                    rot = App.Rotation(u, math.degrees(theta))
                    # split the grab-point motion into the tangential part
                    # (orbit about the drive axis) and the rest along the own
                    # axis (slide): project out the circle-tangent component
                    # so a circular handle swing does not read as a slide
                    if n0 > 1e-6:
                        that = u.cross(v0) / n0
                    else:
                        that = u1
                    delta = tgt_pnt - g_world
                    arc = abs(delta.dot(that))
                    d_dec = delta.dot(u1) - delta.dot(that) * that.dot(u1)
                    # clamp the per-step slide: the solver rejects targets too
                    # far along a coupled axis, which would freeze the drag
                    if abs(d_dec) >= arc:
                        d_ax1 = max(-5.0, min(5.0, d_dec))
                        tgt = App.Placement(P.Base + u1 * d_ax1, P.Rotation)
                    else:
                        tgt = App.Placement(rot.multVec(P.Base - A) + A,
                                            rot.multiply(P.Rotation))
                    drag_asm.dragPartToPlacement(drag_root, tgt, False, False)
                    handled = True
            # actuate the root's own joint first: rotate the root about its own
            # joint axis by the angle the grab point sweeps around that axis, so
            # the grabbed part itself can turn on its joint (the position-steer
            # step below then moves the rest of the chain and keeps this
            # rotation). Skipped in drag_rot mode, where the drive-axis rotation
            # already covers the root's joint.
            if drag_self_axis is not None and not drag_rot:
                A1, u1 = drag_self_axis
                P = drag_root.Placement
                g_world = P.multVec(grab_point_local)
                w0 = g_world - A1
                w0 = w0 - u1 * w0.dot(u1)
                w1 = tgt_pnt - A1
                w1 = w1 - u1 * w1.dot(u1)
                m0 = w0.Length
                m1 = w1.Length
                if m0 > 1e-6 and m1 > 1e-6:
                    cos_t = max(-1.0, min(1.0, (w0 * w1) / (m0 * m1)))
                    sin_t = u1.dot(w0.cross(w1)) / (m0 * m1)
                    theta = math.atan2(sin_t, cos_t)
                    rot1 = App.Rotation(u1, math.degrees(theta))
                    drag_asm.dragPartToPlacement(
                        drag_root,
                        App.Placement(rot1.multVec(P.Base - A1) + A1,
                                      rot1.multiply(P.Rotation)),
                        False, False)
            if drag_rot and drag_axis is not None \
                    and (drag_self_axis is None
                         or _axes_parallel(drag_axis, drag_self_axis)):
                # the root's origin is locked onto its own joint axis, so
                # position steering cannot move it: rotate the root about the
                # drive joint axis by the angle the grab point sweeps. Only
                # when the drive axis is the root's own joint axis (e.g. a
                # door on its hinge); otherwise the slide step above handles
                # the root and this branch is skipped
                A, u = drag_axis
                P = drag_root.Placement
                g_world = P.multVec(grab_point_local)
                v0 = g_world - A
                v0 = v0 - u * v0.dot(u)
                v1 = tgt_pnt - A
                v1 = v1 - u * v1.dot(u)
                n0 = v0.Length
                n1 = v1.Length
                rot = App.Rotation()
                if n0 > 1e-6 and n1 > 1e-6:
                    cos_t = max(-1.0, min(1.0, (v0 * v1) / (n0 * n1)))
                    sin_t = u.dot(v0.cross(v1)) / (n0 * n1)
                    theta = math.atan2(sin_t, cos_t)
                    rot = App.Rotation(u, math.degrees(theta))
                tgt = App.Placement(rot.multVec(P.Base - A) + A,
                                    rot.multiply(P.Rotation))
                drag_asm.dragPartToPlacement(drag_root, tgt, False, False)
            elif not handled:
                drag_asm.dragPartToPlacement(
                    drag_root,
                    App.Placement(tgt_pnt, drag_root.Placement.Rotation),
                    False,  # enableUndo
                    True,   # freeRotation: rotation left to the solver
                    grab_point_local)
            # report where the grab point actually ended up (world coords)
            return drag_asm_plc.multVec(drag_root.Placement.multVec(grab_point_local))
        except Exception as e:
            import sys as _sys3
            print("XR assembly drag failed, falling back to direct move:", e,
                  file=_sys3.stderr)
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
    if not selection:
        return None
    obj = selection[0].Object
    if obj is None:
        return None
    subs = selection[0].SubElementNames
    if not len(subs):
        return None
    sub = subs[0]
    if sub.startswith('Face') and sub[4:].isdigit():
        face_index = int(sub[4:])
        # FreeCAD face index starts at 1
        if face_index > len(obj.Shape.Faces):
            return None
        face = obj.Shape.Faces[face_index - 1]
        # point picked at edit start, not the (possibly stale) selection
        # point - matters for curved faces; guards against None as well
        point = edit_sel_pnt if edit_sel_pnt is not None else sel_pnt
        if point is None:
            return None
        u, v = face.Surface.parameter(point)
        normal = face.normalAt(u, v)
        return normal
    else:
        return None


def get_sel_vec():
    if (curr_sel):
        if (curr_sel['PickedPoint']):
            return curr_sel['PickedPoint']
    return None


def _notify_scene_changed():
    # async VR renderer: re-extract the document scene on a later frame
    try:
        Gui.VR.sceneContentChanged()
    except Exception:
        pass


def recompute():
    App.ActiveDocument.recompute()
    _notify_scene_changed()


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
_last_recompute_ts = 0.0


def get_active_body():
    return Gui.ActiveDocument.ActiveView.getActiveObject("pdbody")


def toggle_active_body_visibility():
    _notify_scene_changed()
    body = get_active_body()
    if body:
        body.ViewObject.Visibility = not body.ViewObject.Visibility


def update_edit_transf(con_plac):
    _notify_scene_changed()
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
        # Length is the distance dragged along Direction (the face normal).
        # AlongSketchNormal must stay False: with True the engine rescales
        # Length by 1/|Direction . sketchNormal| (FeatureExtrude.cpp), which
        # distorts the length or fails with "direction is orthogonal to
        # sketch's normal vector" when the profile normal differs from the
        # selected face normal.
        curr_feature_obj.AlongSketchNormal = False
        abs_length = abs(length)
        if abs_length < 0.1:  # avoid 0 length feature at the start of dragging
            abs_length = 0.1
        curr_feature_obj.Length = abs_length
        curr_feature_obj.Direction = normal
        if length > 0:
            curr_feature_obj.Reversed = False
        else:
            curr_feature_obj.Reversed = True
        # throttle recomputes during the drag (max ~20/s); the final state
        # is always recomputed in set_finish_edit()
        global _last_recompute_ts
        now = time.monotonic()
        if now - _last_recompute_ts >= 0.05:
            _last_recompute_ts = now
            recompute()

    return s_pnt


def _valid_profile_subobjs(obj, sub_objs):
    """Subelement names that actually exist on the profile object. find_add_body
    can replace the profile object (a Draft wire face is converted to a sketch,
    which has no Face* subelements); keeping stale subelement names produces an
    invalid feature with a null shape, so fall back to the whole object."""
    if sub_objs == ['']:
        return sub_objs
    sub = sub_objs[0]
    if not sub:
        return sub_objs
    if not hasattr(obj, 'Shape') or obj.Shape.isNull():
        return ['']
    shape = obj.Shape
    for prefix, attr in (('Face', 'Faces'), ('Edge', 'Edges'),
                         ('Wire', 'Wires'), ('Vertex', 'Vertexes'),
                         ('Shell', 'Shells'), ('Solid', 'Solids')):
        if sub.startswith(prefix) and sub[len(prefix):].isdigit():
            idx = int(sub[len(prefix):])
            return sub_objs if 1 <= idx <= len(getattr(shape, attr)) else ['']
    return ['']


def set_start_edit(con_plac, view):
    _notify_scene_changed()
    """con_plac: controller placement in document coordinates."""
    doc = App.ActiveDocument
    ray_axis = con_plac.Rotation.multVec(App.Vector(0, 0, 1))
    vec_start = con_plac.Base
    vec_dir = -ray_axis
    info = view.getObjectInfoRay(vec_start, vec_dir)
    global initial_edit_plac
    global curr_feature_obj, curr_obj
    global edit_sel_pnt
    global length
    selection = Gui.Selection.getSelectionEx()
    if not selection:
        print("Pad/Pocket failed, no object selected")
        return
    curr_obj = selection[0].Object
    if not curr_obj:
        print("Pad/Pocket failed, no object selected")
        return
    edit_sel_pnt = None
    length = 0
    if (info):
        # the ray must hit the profile object, otherwise the drag point
        # would not lie on the profile plane
        if info['Object'] != curr_obj.Name:
            print("Pad/Pocket failed: ray hits", info['Object'],
                  "instead of the selected", curr_obj.Name)
            return
        edit_sel_pnt = info['PickedPoint']
    else:
        print("Pad/Pocket failed: ray hits nothing")
        return
    initial_edit_plac = con_plac
    curr_feature_obj = None
    # use the selected subelement (eg. a face) as the profile when one is
    # selected - a whole-object profile only works for sketches/2D objects,
    # while solids (eg. a cube-builder Box or a Body BaseFeature) must be
    # padded/pocketed from the selected face
    sub_objs = ['', ]
    subs = selection[0].SubElementNames
    if len(subs):
        sub_objs = [subs[0], ]
    if edit_mode == EditMode.PAD:
        body = find_add_body()
        if not curr_obj:  # asking again, since adding obj to the Body might fail
            print(f"Pad failed, no object added to {body.Label}")
            return
        curr_feature_obj = body.newObject('PartDesign::Pad', 'Pad')
        curr_feature_obj.Profile = (curr_obj, _valid_profile_subobjs(curr_obj, sub_objs))
        curr_obj.ViewObject.Visibility = False
        curr_feature_obj.ViewObject.Visibility = True
    elif edit_mode == EditMode.POCKET:
        # subtractive feature cannot be first, so don't allow Body creation
        body = find_add_body(allow_creation=False)
        if body is None:
            print("Pocket failed, no active Body")
            return
        if not is_body_solid(body):
            print(f"Pocket failed, {body.Label} is not solid")
            return
        if not curr_obj:
            print("Pocket failed, no object selected")
            return
        curr_feature_obj = body.newObject('PartDesign::Pocket', 'Pocket')
        curr_feature_obj.Profile = (curr_obj, _valid_profile_subobjs(curr_obj, sub_objs))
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


def cancel_edit_mode():
    """Disarm a pending Pad/Pocket mode that was never started."""
    global edit_mode
    edit_mode = EditMode.NONE


def edit_drag_active():
    """True while a pad/pocket drag is in progress (feature created, edit not
    finished). During the drag the controller ray belongs to the edit, even
    when it crosses the floating edit menu."""
    return (edit_started and curr_feature_obj is not None
            and edit_mode in (EditMode.PAD, EditMode.POCKET))


def _sel_profile():
    """Return (object, subelement) of the current selection or (None, '')."""
    selection = Gui.Selection.getSelectionEx()
    if not selection:
        return None, ''
    sel = selection[0]
    if sel.Object is None:
        return None, ''
    subs = sel.SubElementNames
    return sel.Object, (subs[0] if subs else '')


def can_pad():
    """True when the current selection can serve as a Pad profile."""
    obj, sub = _sel_profile()
    if obj is None:
        return False
    if sub:
        # a face can be padded directly
        return sub.startswith('Face') and sub[4:].isdigit()
    # whole object: only 2D profiles (sketches, wires, standalone faces)
    if not hasattr(obj, 'Shape') or obj.Shape.isNull():
        return False
    return len(obj.Shape.Solids) == 0


def can_pocket():
    """True when the current selection can serve as a Pocket profile.

    A subtractive feature additionally needs an existing solid to subtract
    from: the profile's own Body or the active one.
    """
    if not can_pad():
        return False
    obj, sub = _sel_profile()
    parent_group = obj.getParentGeoFeatureGroup()
    if parent_group and parent_group.TypeId == 'PartDesign::Body':
        return is_body_solid(parent_group)
    return is_body_solid(get_active_body())


def create_pad():
    global edit_mode
    edit_mode = EditMode.PAD


def create_pocket():
    global edit_mode
    edit_mode = EditMode.POCKET


def get_edit_info():
    return edit_mode, length


def get_edit_feature_name():
    """Name of the feature object being edited (pad/pocket), or None."""
    return curr_feature_obj.Name if curr_feature_obj is not None else None


def create_body(add_obj=False):
    doc = App.ActiveDocument
    body = doc.addObject("PartDesign::Body", "Body")
    Gui.ActiveDocument.ActiveView.setActiveObject("pdbody", body)
    if add_obj and curr_obj:
        add_obj_to_body(curr_obj, body)
    return body


def delete_sel_obj():
    _notify_scene_changed()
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
    # prefer the body that already contains the object: a feature created in a
    # different body cannot reference this object's faces (PartDesign forbids
    # cross-body links), which produced an invalid (null shape) feature
    parent_group = obj.getParentGeoFeatureGroup()
    if parent_group and parent_group.TypeId == 'PartDesign::Body':
        return parent_group
    body = get_active_body()
    # create a body if not exists and make it active
    if not body:
        if not allow_creation:
            return None
        body = create_body()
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
            group_before = list(body.Group)
            body.ViewObject.dropObject(obj, None, '', [])
            # dropObject converts a solid (eg. a cube-builder Box) into a
            # BaseFeature wrapper inside the body - continue editing with
            # the wrapper instead of aborting
            new_objs = [o for o in body.Group if o not in group_before]
            if new_objs:
                curr_obj = new_objs[0]
                sel = Gui.Selection.getSelectionEx()
                if sel and sel[0].SubElementNames:
                    sub = sel[0].SubElementNames[0]
                    pts = sel[0].PickedPoints
                    p = pts[0] if pts else App.Vector(0, 0, 0)
                    Gui.Selection.clearSelection()
                    Gui.Selection.addSelection(
                        App.ActiveDocument.Name, curr_obj.Name, sub,
                        p.x, p.y, p.z)
            else:
                clear_selection()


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
