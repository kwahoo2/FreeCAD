# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 FreeCAD Developers
# SPDX-FileNotice: Part of the FreeCAD project.

"""Locomotion and teleport for the built-in VR mode, implemented in Python.

All controller input reaches this module exclusively through the
FreeCADGui.VR Python API: the per-frame state via Gui.VR.controllerState()
and edge events via Gui.VR.addEventHandler(). The C++ side only captures
input (sync/locate), renders and updates the controller gizmos -- it has no
reaction paths of its own, so there are no edge cases when a user script
"steals" an event by returning True from its handler.

Movement ("free" scheme, as in the old C++ implementation):
  - primary controller stick: translate the world along the controller's
    Z axis (push the world away / pull it closer)
  - secondary controller stick: rotate the world around the secondary
    controller position
Teleport:
  - trigger_released on the secondary controller casts a ray from the
    controller along its -Z axis (Gui.VR.rayPick) and moves the world so
    the head lands on the hit point.

The handlers register with INTERNAL_PRIORITY so user scripts (priority 0
by default) can steal events from the internal logic.
"""

import time

import FreeCAD as App
import FreeCADGui as Gui

try:
    from PySide6.QtCore import QTimer
except ImportError:  # Qt5 fallback
    from PySide2.QtCore import QTimer

PRIMARY_HAND = 0    # left on most systems
SECONDARY_HAND = 1  # right

MOVE_SPEED = 5.0    # m/s at full stick deflection (was movSpeed = dt * 5 in C++)
ROT_SPEED = 2.5     # rad/s at full stick deflection (was 0.5 * movSpeed)
DEADZONE = 0.05

# Gui.VR.addEventHandler priority for the internal logic; user scripts use 0
# by default and therefore run first and may steal events.
INTERNAL_PRIORITY = -100

# tunables, also driven from the VR menu (menus.py) and stored in preferences
scheme = "FREE"            # "FREE" or "ARCH" (movement scheme, menu radio group 1)
user_mov_speed = 0.5       # linear speed multiplier (menu slider, 0..1)
user_rot_speed = 0.5       # rotational speed multiplier (menu slider, 0..1)
lock_to_floor = False      # arch scheme: keep world yaw-only at head height

_timer = None        # fast QTimer driving the stick movement
_watcher = None      # slow QTimer detecting VR start/stop
_last_tick = 0.0
_started = False
_menu_visible = False  # set by menus.py; movement pauses while the menu is open


def set_scheme(s):
    global scheme
    scheme = "ARCH" if s == "ARCH" else "FREE"


def set_lock_to_floor(enabled):
    global lock_to_floor
    lock_to_floor = bool(enabled)


def set_menu_visible(visible):
    global _menu_visible
    _menu_visible = bool(visible)


def _quat_to_rotation(q):
    return App.Rotation(q[0], q[1], q[2], q[3])


def _rotation_to_quat(r):
    q = r.Q  # (x, y, z, w), same component order as the Gui.VR API
    return (q[0], q[1], q[2], q[3])


def _apply_world_transform(placement):
    Gui.VR.setWorldTransform(
        (placement.Base.x, placement.Base.y, placement.Base.z),
        _rotation_to_quat(placement.Rotation),
    )


def _world_placement():
    wt = Gui.VR.worldTransform()
    return App.Placement(
        App.Vector(*wt["translation"]), _quat_to_rotation(wt["orientation"]))


def head_scene_pose():
    """Head pose in scene space: M_cam = H * W (same as the C++ camera)."""
    head = Gui.VR.headPose()
    if head is None:
        return None
    h = App.Placement(App.Vector(*head["position"]),
                      _quat_to_rotation(head["orientation"]))
    m = h.multiply(_world_placement())
    return m.Base, m.Rotation


def controller_scene_pose(hand):
    """Controller pose in scene space, same math as the C++ gizmo:
    M_gizmo = M_cam * H^-1 * M_local with M_cam = H * W (H = head pose,
    W = world transform). This keeps the controller fixed relative to the
    head when the world transform changes (teleport / stick locomotion)."""
    state = Gui.VR.controllerState(hand)
    head = Gui.VR.headPose()
    if state is None or head is None:
        return None
    h = App.Placement(App.Vector(*head["position"]),
                      _quat_to_rotation(head["orientation"]))
    c = App.Placement(App.Vector(*state["position"]),
                      _quat_to_rotation(state["orientation"]))
    m = h.multiply(_world_placement()).multiply(h.inverse()).multiply(c)
    return m.Base, m.Rotation


def _move_free(world, dt):
    """Scheme "free": primary stick translates the world along the controller
    axis, secondary stick rotates the world around the secondary controller."""
    moved = False
    primary = Gui.VR.controllerState(PRIMARY_HAND)
    if primary and primary["poseActive"]:
        sy = primary["actions"].get("stick_y", 0.0)
        if abs(sy) > DEADZONE:
            pose = controller_scene_pose(PRIMARY_HAND)
            con_z = pose[1].multVec(App.Vector(0, 0, 1))
            world.Base = world.Base + con_z * (-sy * MOVE_SPEED * dt * user_mov_speed)
            moved = True

    secondary = Gui.VR.controllerState(SECONDARY_HAND)
    if secondary and secondary["poseActive"]:
        actions = secondary["actions"]
        sx = actions.get("stick_x", 0.0)
        sy = actions.get("stick_y", 0.0)
        if abs(sx) > DEADZONE or abs(sy) > DEADZONE:
            pose = controller_scene_pose(SECONDARY_HAND)
            con_x = pose[1].multVec(App.Vector(1, 0, 0))
            con_z = pose[1].multVec(App.Vector(0, 0, 1))
            center = pose[0]
            padrot = (App.Rotation(con_x, -sy * ROT_SPEED * dt * user_rot_speed)
                      * App.Rotation(con_z, -sx * ROT_SPEED * dt * user_rot_speed))
            # transform p -> center + padrot * (p - center), i.e. combineLeft
            t = App.Placement(center - padrot.multVec(center), padrot)
            world = t.multiply(world)
            moved = True
    return world, moved


def _move_arch(world, dt):
    """Scheme "arch" (ported from the old C++ controlScheme == 1): primary
    stick moves up/down and left/right relative to the HMD heading, secondary
    stick moves forward/backward and rotates the world around its Z axis."""
    moved = False
    head = Gui.VR.headPose()
    r_hmd = _quat_to_rotation(head["orientation"])
    t_hmd = App.Vector(*head["position"])
    # controller/head Z axis in world space (heading reference)
    v = r_hmd.multVec(App.Vector(0, 0, 1))  # (mat02, mat12, mat22)
    fm = MOVE_SPEED * dt * user_mov_speed

    primary = Gui.VR.controllerState(PRIMARY_HAND)
    if primary and primary["poseActive"]:
        a = primary["actions"]
        sx, sy = a.get("stick_x", 0.0), a.get("stick_y", 0.0)
        if abs(sx) > DEADZONE or abs(sy) > DEADZONE:
            step = App.Vector(sx * v.z * fm, sy * fm, -sx * v.x * fm)
            world.Base = world.Base + step
            moved = True

    secondary = Gui.VR.controllerState(SECONDARY_HAND)
    if secondary and secondary["poseActive"]:
        a = secondary["actions"]
        sx, sy = a.get("stick_x", 0.0), a.get("stick_y", 0.0)
        if abs(sx) > DEADZONE or abs(sy) > DEADZONE:
            step = App.Vector(-sy * v.x * fm, 0.0, -sy * v.z * fm)
            world.Base = world.Base + step
            angle = -sx * ROT_SPEED * dt * user_rot_speed
            rot = App.Rotation(App.Vector(0, 1, 0), angle)
            t = App.Placement(t_hmd - rot.multVec(t_hmd), rot)
            world = t.multiply(world)
            moved = True
    return world, moved


def _apply_floor_lock(world):
    """Keep the world yaw-only and the head at its stage height."""
    import math
    head = Gui.VR.headPose()
    r_hmd = _quat_to_rotation(head["orientation"])
    t_hmd = App.Vector(*head["position"])
    q = world.Rotation.Q  # (x, y, z, w)
    x, y, z, w = q
    # yaw (rotation around Y) extracted from the quaternion
    yaw = math.atan2(2.0 * (w * y + x * z), 1.0 - 2.0 * (y * y + x * x))
    world.Rotation = App.Rotation(App.Vector(0, 1, 0), yaw)
    cam_y = (t_hmd + r_hmd.multVec(world.Base)).y
    world.Base.y += t_hmd.y - cam_y
    return world


def _move_tick():
    """One movement step, driven by the analog sticks."""
    global _last_tick
    if not Gui.VR.isActive():
        return
    now = time.monotonic()
    dt = min(now - _last_tick, 0.1)  # clamp huge gaps (debugger, tab switch)
    _last_tick = now
    if dt <= 0.0 or _menu_visible:
        return

    world = _world_placement()
    if scheme == "ARCH":
        world, moved = _move_arch(world, dt)
    else:
        world, moved = _move_free(world, dt)

    if moved:
        if lock_to_floor:
            world = _apply_floor_lock(world)
        _apply_world_transform(world)


def _controller_scene_ray(hand):
    """Ray (origin, direction) of a controller in scene (document) space.

    The controller gizmo sits at M_gizmo = M_local * M_world in the scene
    (SoTransform::combineLeft semantics), and the picking ray goes along the
    gizmo's -Z axis.
    """
    state = Gui.VR.controllerState(hand)
    world = _world_placement()
    r_local = _quat_to_rotation(state["orientation"])
    t_local = App.Vector(*state["position"])
    origin = t_local + r_local.multVec(world.Base)
    r_gizmo = r_local.multiply(world.Rotation)
    direction = r_gizmo.multVec(App.Vector(0, 0, -1))
    return origin, direction


def _on_trigger_released(name, hand):
    """Teleport: on trigger release, move the head to the picked point."""
    if hand != SECONDARY_HAND:
        return False
    origin, direction = _controller_scene_ray(hand)
    hit = Gui.VR.rayPick(
        (origin.x, origin.y, origin.z), (direction.x, direction.y, direction.z))
    if not hit:
        return False  # nothing picked: do not steal the event
    point = hit["point"]

    # camera position in scene space: M_cam = M_hmd * M_world
    head = Gui.VR.headPose()
    r_hmd = _quat_to_rotation(head["orientation"])
    t_hmd = App.Vector(*head["position"])
    world = _world_placement()
    cam = t_hmd + r_hmd.multVec(world.Base)

    # keep the head height: target y is the stage-space head height
    t_teleport = App.Vector(point[0], point[1], point[2]) - cam \
        + App.Vector(0, head["position"][1], 0)
    # worldTransform->combineRight(teleportTransf)
    new_world = world.multiply(App.Placement(t_teleport, App.Rotation()))
    _apply_world_transform(new_world)
    return True  # teleport consumed the trigger_released event


def _start():
    global _timer, _last_tick, _started
    if _started:
        return
    _started = True
    _last_tick = time.monotonic()
    Gui.VR.addEventHandler(
        _on_trigger_released, event="trigger_released", priority=INTERNAL_PRIORITY)
    _timer = QTimer()
    _timer.setInterval(20)  # 50 Hz movement updates
    _timer.timeout.connect(_move_tick)
    _timer.start()


def _stop():
    global _timer, _started
    if not _started:
        return
    _started = False
    if _timer is not None:
        _timer.stop()
        _timer = None
    try:
        Gui.VR.removeEventHandler(_on_trigger_released)
    except ValueError:
        pass


def _watch():
    """Detect VR session start/stop and start/stop the internal logic."""
    try:
        active = bool(Gui.VR.isActive())
    except Exception:
        return
    if active and not _started:
        _start()
    elif not active and _started:
        _stop()


def start_watcher():
    """Start watching for VR sessions. Called from InitGui.py."""
    global _watcher
    if _watcher is not None:
        return
    _watcher = QTimer()
    _watcher.setInterval(250)
    _watcher.timeout.connect(_watch)
    _watcher.start()
