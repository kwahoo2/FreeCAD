# VR module (built-in OpenXR support)

Performance-critical parts of VR (per-frame action sync, pose location, rendering)
live in C++ (`src/Gui/CoinXRWidget.*`). This module hosts the Python side
(movement, menus, document interaction) and consumes the input state through
the `FreeCADGui.VR` binding (`src/Gui/VRSessionPy.cpp`).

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
```
