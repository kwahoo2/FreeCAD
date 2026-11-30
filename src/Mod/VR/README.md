# VR module (built-in OpenXR support)

Performance-critical parts of VR (per-frame action sync, pose location, rendering,
controller gizmo poses) live in C++ (`src/Gui/CoinXRWidget.*`). **All reactions to
controller input (movement, teleport, picking) live in Python** in this module
(`locomotion.py`) and consume the input state through the `FreeCADGui.VR` binding
(`src/Gui/VRSessionPy.cpp`). The C++ side has no input-reaction paths of its own,
so a user script can steal any event by returning `True` from its handler — there
are no special cases.

Built-in behavior (registered with `INTERNAL_PRIORITY = -100`, so user scripts
with the default priority 0 run first and may steal the events):

- primary stick: translate the world along the controller axis ("Free" scheme)
  or move relative to the HMD heading ("Arch" scheme)
- secondary stick: rotate the world around the secondary controller
- primary controller trigger: show/hide the VR menu (`menu.py`, ported from
  freecad-xr-workbench) and pick its widgets with the controller ray
- secondary controller trigger: document interaction (`interaction.py`,
  ported from freecad-xr-workbench): teleport, object selection/dragging,
  line & cube builders, working plane, and the edit menu (delete object,
  create body, pad/pocket) — see `docinteraction.py` and `preview.py`

The menu scenegraph and the picking ray are attached to the GUI root of the XR
scene, exposed to Python as `Gui.VR.guiRoot()` (a `pivy.coin.SoSeparator`).

## Controller models

`controllers.py` loads the Inventor models `Resources/controllers/left_con.iv`
/ `right_con.iv` (ported from freecad-xr-workbench) onto the GUI root and
updates their poses from `Gui.VR.controllerState()`; the fallback cube gizmos
are hidden via `Gui.VR.setControllerGizmosVisible(False)`.

OpenXR render-model extensions (`XR_EXT_interaction_render_model`,
`XR_EXT_render_model`, `XR_FB_render_model`) would provide runtime glTF
controller models, but Monado does not implement them and Coin cannot parse
glTF directly, so the bundled `.iv` models are used.

## Qt widget overlays

`qtwidgets.py` shows dock widgets ("Tree view", "Tasks") as overlays glued to
the primary controller. The rendering itself is done in C++
(`src/Gui/VRQtOverlay.cpp`, `Gui.VR.overlay*`): the widget is rasterized with
`QPainter` on a `QOpenGLPaintDevice` straight into an FBO (throttled to ~10 Hz,
only while visible — no QImage/SoSFImage round trip) and drawn as a posed,
depth-tested quad per eye in the XR frame. Picking is a ray-quad intersection
(`Gui.VR.overlayPick`); clicks are projected back into Qt mouse events in
Python. Toggled with the "Toggle Overlay" menu button.

## Reading controller state

```python
import FreeCADGui as Gui

if Gui.VR.isActive():
    head = Gui.VR.headPose()          # {'position': (x,y,z), 'orientation': (x,y,z,w), 'fov': (l,r,t,b)}
    left = Gui.VR.controllerState(0)  # hand 0 = left, 1 = right
    right = Gui.VR.controllerState(1)
    print(left["position"], left["poseActive"])
    a = left["actions"]               # generic, name-keyed map of all bound actions
    print(a["trigger"], a["stick_x"], a["stick_y"], a["squeeze"],
          a["a"], a["b"], a["menu"])
```

`controllerState(hand)` returns `None` when VR is off. New inputs (buttons,
axes) only add entries to `actions` — no API change needed.

## Reacting to input events (addEventHandler)

```python
import FreeCADGui as Gui

def on_button(name, hand):
    print(name, hand)
    if name == "a_pressed":
        return True   # "steal" the event: lower-priority handlers and
                      # Gui.VR.pollEvents() will not see it

# user scripts: default priority 0; the internal Mod/VR logic should use a
# low priority (see INTERNAL_PRIORITY in InitGui.py, -100)
Gui.VR.addEventHandler(on_button, event="a_pressed", priority=10)
Gui.VR.addEventHandler(on_button)                 # all events
Gui.VR.removeEventHandler(on_button)              # unregister
```

Handlers run in priority order (higher first). Events are tuples
`(name, hand)`, e.g. `('trigger_pressed', 0)`, `('a_released', 1)`.
`Gui.VR.pollEvents()` returns the pending, not-stolen events as a list.

## Testing without a headset (simulateEvent)

```python
Gui.VR.simulateEvent("a_pressed", 0)   # goes through the same dispatch path
print(Gui.VR.pollEvents())             # unconsumed events, e.g. [('a_pressed', 0)]
```

## Moving the world

```python
Gui.VR.setWorldTransform((0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 1.0))  # translation, quaternion
print(Gui.VR.worldTransform())  # {'translation': (x,y,z), 'orientation': (x,y,z,w)}
```

## Picking in the 3D scene (rayPick)

```python
hit = Gui.VR.rayPick((0.0, 1.3, -0.5), (0.0, 0.0, -1.0))
# -> {'point': (x, y, z)} or None; origin/direction in scene (document) space,
#    the same space the controller gizmos are drawn in
```
