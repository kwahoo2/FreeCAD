// SPDX-License-Identifier: LGPL-2.1-or-later
/****************************************************************************
 *                                                                          *
 *   Copyright (c) 2026 FreeCAD Developers                                 *
 *                                                                          *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                          *
 *   This program is free software; you can redistribute it and/or modify *
 *   under the terms of the GNU Lesser General Public License (GPL) as    *
 *   published by the Free Software Foundation; either version 2 of the    *
 *   License, or (at your option) any later version.                       *
 *   See the LICENSE file in the root of this distribution for details.     *
 *                                                                          *
 ***************************************************************************/

#ifndef GUI_VRSESSIONPY_H
#define GUI_VRSESSIONPY_H

#if BUILD_OPENXR

#include <Base/PyObjectBase.h>
#include <CXX/Extensions.hxx>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Gui
{

/**
 * @brief Python singleton for reading the VR (OpenXR) input state.
 *
 * Exposed as FreeCADGui.VR. The C++ side keeps only the performance-critical
 * parts (per-frame action sync/locate and rendering); everything else
 * (movement logic, menus, document interaction) is meant to live in Python
 * in Mod/VR and consume this API.
 *
 * Names deliberately avoid "xr" so they do not clash with the pyopenxr
 * module in Python.
 *
 * Example:
 *   import FreeCADGui as Gui
 *   if Gui.VR.isActive():
 *       state = Gui.VR.controllerState(0)   # left controller
 *       print(state["position"], state["trigger"])
 *       events = Gui.VR.pollEvents()        # [("trigger_pressed", 0), ...]
 */
class VRSessionPy: public Py::PythonExtension<VRSessionPy>
{
public:
    static void init_type();  // announce properties and methods
    static VRSessionPy* getInstance();

    VRSessionPy();
    ~VRSessionPy() override;

    Py::Object repr() override;
    Py::Object getattr(const char* name) override;

    Py::Object isActive(const Py::Tuple&);          // isActive() -> bool
    Py::Object headPose(const Py::Tuple&);          // headPose() -> dict
    Py::Object controllerState(const Py::Tuple&);   // controllerState(hand) -> dict
    Py::Object pollEvents(const Py::Tuple&);        // pollEvents() -> list of (name, hand)
    Py::Object setWorldTransform(const Py::Tuple&); // setWorldTransform((x,y,z), (x,y,z,w))
    Py::Object worldTransform(const Py::Tuple&);    // worldTransform() -> dict
    Py::Object addEventHandler(const Py::Tuple& args, const Py::Dict& kwargs); // addEventHandler(fn, event=None, priority=0)
    Py::Object removeEventHandler(const Py::Tuple&); // removeEventHandler(fn)
    Py::Object simulateEvent(const Py::Tuple&);     // simulateEvent(name, hand) -- testing without hardware
    Py::Object rayPick(const Py::Tuple&);           // rayPick(origin, direction) -> {'point': (x,y,z)} or None
    Py::Object gpuPick(const Py::Tuple&);           // gpuPick() -> {'id': int, 'point': (x,y,z)} or None (async renderer)
    Py::Object triStats(const Py::Tuple&);          // triStats() -> [triangles, lines, points, uniqueObjects]
    Py::Object guiRoot(const Py::Tuple&);           // guiRoot() -> pivy SoSeparator for VR menus/GUI, or None
    Py::Object pickRoot(const Py::Tuple&);         // pickRoot() -> pivy SoSeparator under wSep (ray-pickable VR helpers), or None
    Py::Object menuContentChanged(const Py::Tuple&);  // mark VR menu scenegraphs for re-extraction (async renderer)
    Py::Object sceneContentChanged(const Py::Tuple&); // mark the document scene for re-extraction (async renderer)
    Py::Object beginEdit(const Py::Tuple&); // edit session: draw named objects live from the Coin tree (async renderer)
    Py::Object endEdit(const Py::Tuple&);   // end the edit session, re-extract into the static batch
    Py::Object setPickHighlightEnabled(const Py::Tuple&); // enable/disable the preselection highlight (async renderer)
    Py::Object setBuilderRay(const Py::Tuple&);   // setBuilderRay(point or None): Python-owned right-hand ray (async renderer)
    Py::Object rayState(const Py::Tuple&);        // rayState() -> {'visible': bool, 'clipped': bool, 'end': (x,y,z)} (async renderer)
    Py::Object setModelScale(const Py::Tuple&);   // setModelScale(sf): workplace mm->m scale (menu scale slider)
    Py::Object modelScale(const Py::Tuple&);      // modelScale() -> float
    Py::Object setControllerGizmosVisible(const Py::Tuple&); // setControllerGizmosVisible(bool)
    Py::Object overlayDockNames(const Py::Tuple&);   // overlayDockNames() -> [str]
    Py::Object overlayAdd(const Py::Tuple&);         // overlayAdd(name) -> index
    Py::Object overlayRemove(const Py::Tuple&);      // overlayRemove(index)
    Py::Object overlayClear(const Py::Tuple&);       // overlayClear()
    Py::Object overlaySetVisible(const Py::Tuple&);  // overlaySetVisible(index, bool)
    Py::Object overlaySetPose(const Py::Tuple&);     // overlaySetPose(index, pos, quat, w, h)
    Py::Object overlayPick(const Py::Tuple&);        // overlayPick(index, origin, dir) -> {'uv':..,'point':..} or None

    // Called by CoinXRWidget when input edge events are detected (GIL must be held by caller).
    // Broadcasts (name, hand) to registered handlers in priority order (higher first).
    // If a handler returns a truthy value, the event is "stolen": it is not dispatched to
    // lower-priority handlers and NOT queued for pollEvents() -- so user scripts can consume
    // an event before the internal Mod/VR logic sees it. Returns the unconsumed events.
    static std::vector<std::pair<std::string, int>> dispatchEvents(
        const std::vector<std::pair<std::string, int>>& events);

private:
    struct EventHandler {
        Py::Object fn;
        std::string filter; // optional event-name filter
        int priority = 0;   // higher priority handlers run first and may steal the event
    };
    static VRSessionPy* instance;
    // NB: kept as members (not statics) on purpose: the singleton instance is owned by the
    // FreeCADGui module dict, so these Py::Object handlers are released while the Python
    // interpreter is still alive during module teardown. Static Py::Object storage would
    // be destroyed after Py_Finalize and crash.
    std::mutex handlersMutex;
    std::vector<EventHandler> handlers; // kept sorted by priority, descending
};

}  // namespace Gui

#endif  // BUILD_OPENXR

#endif  // GUI_VRSESSIONPY_H
