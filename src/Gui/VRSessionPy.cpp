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

#include "PreCompiled.h"

#if BUILD_OPENXR

#include "VRSessionPy.h"
#include "CoinXRWidget.h"
#include "VRAsyncRenderer.h"
#include "VRQtOverlay.h"
#include "View3DInventorXRViewer.h"

#include <Base/Interpreter.h>
#include <Base/Console.h>
#include <algorithm>

using namespace Gui;

VRSessionPy* VRSessionPy::instance = nullptr;

VRSessionPy* VRSessionPy::getInstance()
{
    if (!instance) {
        instance = new VRSessionPy();
    }
    return instance;
}

VRSessionPy::VRSessionPy() = default;

VRSessionPy::~VRSessionPy() = default;

Py::Object VRSessionPy::repr()
{
    return Py::String("<VR session (FreeCADGui.VR)>");
}

Py::Object VRSessionPy::getattr(const char* name)
{
    return Py::PythonExtension<VRSessionPy>::getattr(name);
}

void VRSessionPy::init_type()
{
    behaviors().name("VR");
    behaviors().doc("VR (OpenXR) input state reader; singleton exposed as FreeCADGui.VR");
    behaviors().supportRepr();
    behaviors().supportGetattr();

    add_varargs_method(
        "isActive",
        &VRSessionPy::isActive,
        "isActive() -> bool\n"
        "--\n"
        "\n"
        "True while a VR session is running (the Virtual Reality view is open).");

    add_varargs_method(
        "headPose",
        &VRSessionPy::headPose,
        "headPose() -> dict\n"
        "--\n"
        "\n"
        "Head pose of the HMD. Returns a dict with 'position' (x, y, z),\n"
        "'orientation' (quaternion x, y, z, w) and 'fov' (left, right, top, bottom) in radians.");

    add_varargs_method(
        "controllerState",
        &VRSessionPy::controllerState,
        "controllerState(hand) -> dict\n"
        "--\n"
        "\n"
        "State of one controller, hand = 0 (left) or 1 (right). Returns a dict with\n"
        "'poseActive' (bool), 'position' (x, y, z), 'orientation' (quaternion x, y, z, w) and\n"
        "'actions': a dict of all bound actions by name, e.g. {'trigger': 0.0, 'squeeze': 0.0,\n"
        "'stick_x': 0.0, 'stick_y': 0.0, 'a': False, 'b': False, 'menu': False} -- new inputs\n"
        "only add entries there, the API stays stable.");

    add_varargs_method(
        "pollEvents",
        &VRSessionPy::pollEvents,
        "pollEvents() -> list\n"
        "--\n"
        "\n"
        "Returns and clears the pending input edge events. Each event is a tuple\n"
        "(name, hand), e.g. ('trigger_pressed', 0) or ('trigger_released', 1).\n"
        "Events consumed (stolen) by an addEventHandler() callback are not queued here.");

    add_varargs_method(
        "setWorldTransform",
        &VRSessionPy::setWorldTransform,
        "setWorldTransform(translation, orientation)\n"
        "--\n"
        "\n"
        "Set the world transform applied to the VR scene.\n"
        "translation = (x, y, z), orientation = quaternion (x, y, z, w).");

    add_varargs_method(
        "worldTransform",
        &VRSessionPy::worldTransform,
        "worldTransform() -> dict\n"
        "--\n"
        "\n"
        "Current world transform of the VR scene: {'translation': (x, y, z),\n"
        "'orientation': (x, y, z, w)} or None if VR is off.");

    add_keyword_method(
        "addEventHandler",
        &VRSessionPy::addEventHandler,
        "addEventHandler(fn, event=None, priority=0)\n"
        "--\n"
        "\n"
        "Register a Python callback fn(name, hand) invoked for controller input edge events\n"
        "(e.g. 'a_pressed', 'trigger_released'). If event is given, only matching events are\n"
        "delivered. Handlers run in priority order (higher first); if fn returns a truthy\n"
        "value the event is consumed ('stolen'): lower-priority handlers and pollEvents()\n"
        "do not see it. The internal Mod/VR logic should register with a low priority\n"
        "(e.g. -100) so user scripts can steal events from it.");

    add_varargs_method(
        "removeEventHandler",
        &VRSessionPy::removeEventHandler,
        "removeEventHandler(fn)\n"
        "--\n"
        "\n"
        "Unregister a callback previously added with addEventHandler().");

    add_varargs_method(
        "setControllerGizmosVisible",
        &VRSessionPy::setControllerGizmosVisible,
        "setControllerGizmosVisible(visible)\\n"
        "--\\n"
        "\\n"
        "Show/hide the fallback cube controller gizmos. Mod/VR hides them when it\\n"
        "draws real controller models (loaded from Resources/controllers/*.iv) instead.");

    add_varargs_method(
        "guiRoot",
        &VRSessionPy::guiRoot,
        "guiRoot() -> pivy.coin.SoSeparator or None\\n"
        "--\\n"
        "\\n"
        "Root node of the VR GUI layer (menus, picking ray, labels) in the XR scene.\\n"
        "Mod/VR attaches its menu scenegraphs here. None when VR is off.");

    add_varargs_method(
        "menuContentChanged",
        &VRSessionPy::menuContentChanged,
        "menuContentChanged()\\n"
        "--\\n"
        "\\n"
        "Notify the async VR renderer that a menu scenegraph changed (widget\\n"
        "color/text/geometry); the menus are re-extracted on the next frame.\\n"
        "No-op in the standard Coin renderer or when VR is off.");

    add_varargs_method(
        "sceneContentChanged",
        &VRSessionPy::sceneContentChanged,
        "sceneContentChanged()\\n"
        "--\\n"
        "\\n"
        "Notify the async VR renderer that the document scene changed (objects\\n"
        "added/removed/resized while VR is active); the scene is re-extracted\\n"
        "on a later frame (throttled). No-op in the standard Coin renderer.");

    add_varargs_method(
        "beginEdit",
        &VRSessionPy::beginEdit,
        "beginEdit(names)\\n"
        "--\\n"
        "\\n"
        "Start an edit session for the named document objects (async renderer\\n"
        "only): they are excluded from the extracted static batch and drawn\\n"
        "every frame from their live Coin subtrees, so builders and drags stay\\n"
        "smooth without scene re-extraction. endEdit() puts them back into the\\n"
        "static batch. No-op in the standard Coin renderer.");

    add_varargs_method(
        "endEdit",
        &VRSessionPy::endEdit,
        "endEdit()\\n"
        "--\\n"
        "\\n"
        "End the edit session started with beginEdit(): the edited objects are\\n"
        "re-extracted into the static batch of the async renderer.");

    add_varargs_method(
        "setPickHighlightEnabled",
        &VRSessionPy::setPickHighlightEnabled,
        "setPickHighlightEnabled(enabled)\\n"
        "--\\n"
        "\\n"
        "Enable/disable the preselection edge highlight of the GPU-picked object\\n"
        "in the async VR renderer. No-op in the standard Coin renderer.");

    add_varargs_method(
        "setBuilderRay",
        &VRSessionPy::setBuilderRay,
        "setBuilderRay(point)\\n"
        "--\\n"
        "\\n"
        "Builder-mode override of the right-hand ray in the async VR renderer:\\n"
        "the ray stays visible regardless of the trigger and clips at the given\\n"
        "stage-space placement point (drawn with the hit sphere there). Pass None\\n"
        "to clear the override. No-op in the standard Coin renderer.");

    add_varargs_method(
        "rayState",
        &VRSessionPy::rayState,
        "rayState() -> dict\\n"
        "--\\n"
        "\\n"
        "Diagnostic readback of the right-hand ray as last drawn by the async\\n"
        "renderer: {'visible': bool, 'clipped': bool, 'end': (x, y, z)}.\\n"
        "None in the standard Coin renderer or when VR is off.");

    add_varargs_method(
        "setModelScale",
        &VRSessionPy::setModelScale,
        "setModelScale(sf)\\n"
        "--\\n"
        "\\n"
        "Set the workplace model scale (mm -> m, default 0.001 = real scale).\\n"
        "The async renderer re-extracts the scene because the scale is baked\\n"
        "into the extracted vertices. No-op when VR is off.");

    add_varargs_method(
        "modelScale",
        &VRSessionPy::modelScale,
        "modelScale() -> float\\n"
        "--\\n"
        "\\n"
        "Current workplace model scale (mm -> m, default 0.001).");

    add_varargs_method(
        "pickRoot",
        &VRSessionPy::pickRoot,
        "pickRoot() -> pivy.coin.SoSeparator or None\\n"
        "--\\n"
        "\\n"
        "Separator under the pickable scene root (wSep) for VR helper geometry\\n"
        "(line preview points, working plane); Gui.VR.rayPick() hits it. None when VR is off.");

    add_varargs_method(
        "overlayDockNames",
        &VRSessionPy::overlayDockNames,
        "overlayDockNames() -> list of str\\n"
        "--\\n"
        "\\n"
        "Object names of the main window's dock widgets (e.g. 'Tree view', 'Tasks')\\n"
        "that can be shown as overlays in the XR scene.");

    add_varargs_method(
        "overlayAdd",
        &VRSessionPy::overlayAdd,
        "overlayAdd(objectName) -> int\\n"
        "--\\n"
        "\\n"
        "Attach a dock widget as an XR overlay (rendered to a texture in C++ and drawn\\n"
        "as a posed quad). Returns the overlay index or -1 if not found.");

    add_varargs_method(
        "overlayRemove",
        &VRSessionPy::overlayRemove,
        "overlayRemove(index)\\n--\\n\\nRemove an overlay added with overlayAdd().");

    add_varargs_method(
        "overlayClear",
        &VRSessionPy::overlayClear,
        "overlayClear()\\n--\\n\\nRemove all overlays.");

    add_varargs_method(
        "overlaySetVisible",
        &VRSessionPy::overlaySetVisible,
        "overlaySetVisible(index, visible)\\n--\\n\\nShow/hide an overlay quad.");

    add_varargs_method(
        "overlaySetPose",
        &VRSessionPy::overlaySetPose,
        "overlaySetPose(index, position, orientation, width, height)\\n"
        "--\\n"
        "\\n"
        "Pose of the overlay quad in scene space: position (x,y,z), orientation\\n"
        "quaternion (x,y,z,w), width/height in meters.");

    add_varargs_method(
        "overlayPick",
        &VRSessionPy::overlayPick,
        "overlayPick(index, origin, direction) -> dict or None\\n"
        "--\\n"
        "\\n"
        "Ray-quad intersection with an overlay. Returns {'uv': (u, v), 'point': (x,y,z)}\\n"
        "with u/v in Qt orientation (v from top, ready for widget pixel mapping),\\n"
        "or None. origin/direction in scene space.");

    add_varargs_method(
        "gpuPick",
        &VRSessionPy::gpuPick,
        "gpuPick() -> dict or None\\n"
        "--\\n"
        "\\n"
        "async-render PoC: latest GPU-side pick result. The worker renders object\\n"
        "ids with an orthographic camera attached to the right-hand controller ray\\n"
        "and reads back the center pixel. Returns {'id': int, 'point': (x, y, z),\\n"
        "'normal': (x, y, z), 'object': str, 'part': int, 'kind': 'face'|'line'} --\\n"
        "same fields as rayPick() (point/normal in stage space here, scene space in\\n"
        "rayPick), plus the internal group id. None when the ray hits nothing (or the\\n"
        "async renderer is off).");

    add_varargs_method(
        "triStats",
        &VRSessionPy::triStats,
        "triStats() -> [triangles, lines, points, uniqueObjects]\\n"
        "--\\n"
        "\\n"
        "async-render PoC: extract primitives from the world scene with\\n"
        "SoCallbackAction and return counts. No rendering involved.");

    add_varargs_method(
        "rayPick",
        &VRSessionPy::rayPick,
        "rayPick(origin, direction) -> dict or None\\n"
        "--\\n"
        "\\n"
        "Cast a ray through the 3D scene (SoRayPickAction) and return the closest hit\\n"
        "as {'point': (x, y, z), 'normal': (x, y, z), 'object': str}, or None if the\\n"
        "ray hits nothing. origin and direction are (x, y, z) sequences in scene\\n"
        "(document) space -- the same space as the controller gizmo poses; 'object'\\n"
        "holds the picked path's node names. Used by the Mod/VR teleport logic; user\\n"
        "scripts may use it for their own picking.");

    add_varargs_method(
        "simulateEvent",
        &VRSessionPy::simulateEvent,
        "simulateEvent(name, hand)\n"
        "--\n"
        "\n"
        "Inject a synthetic input edge event, e.g. simulateEvent('a_pressed', 0). It goes\n"
        "through the same dispatch path as real hardware events: handlers run in priority\n"
        "order (a truthy return steals the event) and unconsumed events land in pollEvents().\n"
        "Useful for testing user scripts without a headset.");
}

std::vector<std::pair<std::string, int>> VRSessionPy::dispatchEvents(
    const std::vector<std::pair<std::string, int>>& events)
{
    std::vector<std::pair<std::string, int>> unconsumed = events;
    if (!instance || events.empty()) {
        return unconsumed;
    }
    std::lock_guard<std::mutex> lock(instance->handlersMutex);
    for (const auto& ev : events) {
        bool stolen = false;
        for (const auto& h : instance->handlers) { // sorted by priority, descending
            if (!h.filter.empty() && h.filter != ev.first) {
                continue;
            }
            try {
                Py::Tuple args(2);
                args.setItem(0, Py::String(ev.first));
                args.setItem(1, Py::Int(ev.second));
                Py::Callable cb(h.fn);
                Py::Object result = cb.apply(args);
                if (result.ptr() && PyObject_IsTrue(result.ptr()) == 1) {
                    stolen = true; // handler consumed the event
                    break;
                }
            } catch (const Py::Exception&) {
                Base::Console().error("Gui.VR event handler raised an exception\n");
            }
        }
        if (stolen) {
            unconsumed.erase(std::remove(unconsumed.begin(), unconsumed.end(), ev), unconsumed.end());
        }
    }
    return unconsumed;
}

static CoinXRWidget* activeVrWidget()
{
    View3DInventorXRViewer* viewer = vrActiveViewer();
    return viewer; // View3DInventorXRViewer derives from CoinXRWidget
}

Py::Object VRSessionPy::isActive(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    CoinXRWidget::VRSnapshot snap;
    return Py::Boolean(w && w->vrGetSnapshot(snap));
}

static Py::Tuple vec3ToTuple(const SbVec3f& v)
{
    Py::Tuple t(3);
    t.setItem(0, Py::Float(v[0]));
    t.setItem(1, Py::Float(v[1]));
    t.setItem(2, Py::Float(v[2]));
    return t;
}

static Py::Tuple quatToTuple(const SbRotation& rot)
{
    const SbVec4f& q = rot.getValue();
    Py::Tuple t(4);
    t.setItem(0, Py::Float(q[0]));
    t.setItem(1, Py::Float(q[1]));
    t.setItem(2, Py::Float(q[2]));
    t.setItem(3, Py::Float(q[3]));
    return t;
}

static Py::Dict poseToDict(const SbVec3f& pos, const SbRotation& rot)
{
    Py::Dict dict;
    dict.setItem("position", vec3ToTuple(pos));
    dict.setItem("orientation", quatToTuple(rot));
    return dict;
}

Py::Object VRSessionPy::headPose(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    CoinXRWidget::VRSnapshot snap;
    if (!w || !w->vrGetSnapshot(snap)) {
        return Py::None();
    }
    Py::Dict dict = poseToDict(snap.headPosition, snap.headOrientation);
    Py::Tuple fov(4);
    fov.setItem(0, Py::Float(snap.fovLeft));
    fov.setItem(1, Py::Float(snap.fovRight));
    fov.setItem(2, Py::Float(snap.fovTop));
    fov.setItem(3, Py::Float(snap.fovBottom));
    dict.setItem("fov", fov);
    return dict;
}

Py::Object VRSessionPy::controllerState(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    CoinXRWidget::VRSnapshot snap;
    if (!w || !w->vrGetSnapshot(snap)) {
        return Py::None();
    }
    int hand = 0;
    if (args.length() > 0) {
        PyObject* o = args[0].ptr();
        if (PyFloat_Check(o)) {
            hand = static_cast<int>(PyFloat_AsDouble(o));
        } else if (PyLong_Check(o)) {
            hand = static_cast<int>(PyLong_AsLong(o));
        } else {
            throw Py::TypeError("hand must be an int (0 = left, 1 = right)");
        }
    }
    if (hand < 0 || hand >= 2) {
        throw Py::ValueError("hand must be 0 (left) or 1 (right)");
    }
    const CoinXRWidget::VRControllerSnapshot& c = snap.controllers[hand];
    Py::Dict dict = poseToDict(c.position, c.orientation);
    dict.setItem("poseActive", Py::Boolean(c.poseActive));
    // Generic name-keyed map of all bound actions (future-proof: new buttons only add
    // entries here, e.g. actions["a"], actions["menu"], actions["squeeze"],
    // actions["trigger"], actions["stick_x"], actions["stick_y"]).
    Py::Dict actions;
    for (const auto& kv : c.analogActions) {
        actions.setItem(kv.first.c_str(), Py::Float(kv.second));
    }
    for (const auto& kv : c.digitalActions) {
        actions.setItem(kv.first.c_str(), Py::Boolean(kv.second));
    }
    dict.setItem("actions", actions);
    return dict;
}

Py::Object VRSessionPy::pollEvents(const Py::Tuple&)
{
    Py::List list;
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return list;
    }
    for (const auto& ev : w->vrPollEvents()) {
        Py::Tuple item(2);
        item.setItem(0, Py::String(ev.first));
        item.setItem(1, Py::Int(ev.second));
        list.append(item);
    }
    return list;
}

static int pyToInt(const Py::Object& o, const char* what)
{
    PyObject* p = o.ptr();
    if (PyLong_Check(p)) {
        return static_cast<int>(PyLong_AsLong(p));
    }
    if (PyFloat_Check(p)) {
        return static_cast<int>(PyFloat_AsDouble(p));
    }
    throw Py::TypeError(std::string(what) + " must be an int");
}

Py::Object VRSessionPy::addEventHandler(const Py::Tuple& args, const Py::Dict& kwargs)
{
    if (args.length() < 1) {
        throw Py::ValueError("addEventHandler(fn, event=None, priority=0) expected");
    }
    PyObject* fn = args[0].ptr();
    if (!PyCallable_Check(fn)) {
        throw Py::TypeError("fn must be callable");
    }
    // positional overrides: addEventHandler(fn, event, priority); kwargs may also be used
    std::string filter;
    int priority = 0;
    if (args.length() > 1 && !args[1].isNone()) {
        filter = static_cast<std::string>(Py::String(args[1]));
    }
    if (args.length() > 2 && !args[2].isNone()) {
        priority = pyToInt(args[2], "priority");
    }
    if (kwargs.hasKey("event") && !kwargs.getItem("event").isNone()) {
        filter = static_cast<std::string>(Py::String(kwargs.getItem("event")));
    }
    if (kwargs.hasKey("priority") && !kwargs.getItem("priority").isNone()) {
        priority = pyToInt(kwargs.getItem("priority"), "priority");
    }
    std::lock_guard<std::mutex> lock(instance->handlersMutex);
    // NB: Py::Object(ptr, owned=false) increfs the borrowed pointer from args; passing
    // owned=true here would decref a reference we do not own and crash later.
    EventHandler h{ Py::Object(fn), filter, priority };
    // keep sorted by priority, descending (stable for equal priorities)
    auto pos = std::lower_bound(instance->handlers.begin(), instance->handlers.end(), h,
                                [](const EventHandler& a, const EventHandler& b) { return a.priority > b.priority; });
    instance->handlers.insert(pos, std::move(h));
    return Py::None();
}

Py::Object VRSessionPy::removeEventHandler(const Py::Tuple& args)
{
    if (args.length() < 1) {
        throw Py::ValueError("removeEventHandler(fn) expected");
    }
    PyObject* fn = args[0].ptr();
    std::lock_guard<std::mutex> lock(instance->handlersMutex);
    for (auto it = instance->handlers.begin(); it != instance->handlers.end(); ++it) {
        if (it->fn.ptr() == fn) {
            instance->handlers.erase(it);
            return Py::None();
        }
    }
    throw Py::ValueError("handler not registered");
}

Py::Object VRSessionPy::simulateEvent(const Py::Tuple& args)
{
    if (args.length() < 2) {
        throw Py::ValueError("simulateEvent(name, hand) expected");
    }
    std::string name = static_cast<std::string>(Py::String(args[0]));
    PyObject* h = args[1].ptr();
    int hand = 0;
    if (PyLong_Check(h)) {
        hand = static_cast<int>(PyLong_AsLong(h));
    } else if (PyFloat_Check(h)) {
        hand = static_cast<int>(PyFloat_AsDouble(h));
    } else {
        throw Py::TypeError("hand must be an int");
    }
    std::vector<std::pair<std::string, int>> events{ { name, hand } };
    // GIL is held (called from Python); dispatch like a real event
    std::vector<std::pair<std::string, int>> unconsumed = dispatchEvents(events);
    CoinXRWidget* w = activeVrWidget();
    if (w) {
        w->vrQueueEvents(unconsumed);
    }
    return Py::None();
}

Py::Object VRSessionPy::worldTransform(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::None();
    }
    SbVec3f t;
    SbRotation r;
    w->vrGetWorldTransform(t, r);
    Py::Dict dict;
    dict.setItem("translation", vec3ToTuple(t));
    dict.setItem("orientation", quatToTuple(r));
    return dict;
}

Py::Object VRSessionPy::setControllerGizmosVisible(const Py::Tuple& args)
{
    if (args.size() != 1) {
        throw Py::ValueError("setControllerGizmosVisible(visible) expected");
    }
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::None();
    }
    w->vrSetGizmoVisible(args[0].isTrue());
    return Py::None();
}

static VRQtOverlay* activeOverlay()
{
    CoinXRWidget* w = activeVrWidget();
    return w ? w->vrOverlayPtr() : nullptr;
}

Py::Object VRSessionPy::overlayDockNames(const Py::Tuple&)
{
    Py::List list;
    VRQtOverlay* ov = activeOverlay();
    if (ov) {
        for (const QString& n : ov->dockNames()) {
            list.append(Py::String(n.toStdString()));
        }
    }
    return list;
}

Py::Object VRSessionPy::overlayAdd(const Py::Tuple& args)
{
    if (args.size() != 1) {
        throw Py::ValueError("overlayAdd(objectName) expected");
    }
    VRQtOverlay* ov = activeOverlay();
    if (!ov) {
        return Py::Int(-1);
    }
    const std::string name = static_cast<std::string>(Py::String(args[0]));
    return Py::Int(ov->add(QString::fromStdString(name)));
}

Py::Object VRSessionPy::overlayRemove(const Py::Tuple& args)
{
    VRQtOverlay* ov = activeOverlay();
    if (ov && args.size() == 1) {
        ov->remove(pyToInt(args[0], "index"));
    }
    return Py::None();
}

Py::Object VRSessionPy::overlayClear(const Py::Tuple&)
{
    VRQtOverlay* ov = activeOverlay();
    if (ov) {
        ov->clear();
    }
    return Py::None();
}

Py::Object VRSessionPy::overlaySetVisible(const Py::Tuple& args)
{
    if (args.size() != 2) {
        throw Py::ValueError("overlaySetVisible(index, visible) expected");
    }
    VRQtOverlay* ov = activeOverlay();
    if (ov) {
        ov->setVisible(pyToInt(args[0], "index"), args[1].isTrue());
    }
    return Py::None();
}

Py::Object VRSessionPy::overlaySetPose(const Py::Tuple& args)
{
    if (args.size() != 5) {
        throw Py::ValueError("overlaySetPose(index, position, orientation, width, height) expected");
    }
    VRQtOverlay* ov = activeOverlay();
    if (!ov) {
        return Py::None();
    }
    auto asVec3 = [](const Py::Object& o) {
        Py::Sequence s(o);
        if (s.size() != 3) {
            throw Py::ValueError("expected an (x, y, z) sequence");
        }
        auto asFloat = [](const Py::Object& v) {
            PyObject* p = v.ptr();
            if (PyFloat_Check(p)) return static_cast<float>(PyFloat_AsDouble(p));
            if (PyLong_Check(p)) return static_cast<float>(PyLong_AsLong(p));
            throw Py::TypeError("expected numbers");
        };
        return SbVec3f(asFloat(s[0]), asFloat(s[1]), asFloat(s[2]));
    };
    auto asFloat = [](const Py::Object& v) {
        PyObject* p = v.ptr();
        if (PyFloat_Check(p)) return static_cast<float>(PyFloat_AsDouble(p));
        if (PyLong_Check(p)) return static_cast<float>(PyLong_AsLong(p));
        throw Py::TypeError("expected numbers");
    };
    SbVec3f pos = asVec3(args[1]);
    Py::Sequence q(args[2]);
    if (q.size() != 4) {
        throw Py::ValueError("orientation must be a quaternion (x, y, z, w)");
    }
    SbRotation rot(asFloat(q[0]), asFloat(q[1]), asFloat(q[2]), asFloat(q[3]));
    ov->setPose(pyToInt(args[0], "index"), pos, rot, asFloat(args[3]), asFloat(args[4]));
    return Py::None();
}

Py::Object VRSessionPy::overlayPick(const Py::Tuple& args)
{
    if (args.size() != 3) {
        throw Py::ValueError("overlayPick(index, origin, direction) expected");
    }
    VRQtOverlay* ov = activeOverlay();
    if (!ov) {
        return Py::None();
    }
    auto asVec3 = [](const Py::Object& o) {
        Py::Sequence s(o);
        if (s.size() != 3) {
            throw Py::ValueError("expected an (x, y, z) sequence");
        }
        auto asFloat = [](const Py::Object& v) {
            PyObject* p = v.ptr();
            if (PyFloat_Check(p)) return static_cast<float>(PyFloat_AsDouble(p));
            if (PyLong_Check(p)) return static_cast<float>(PyLong_AsLong(p));
            throw Py::TypeError("expected numbers");
        };
        return SbVec3f(asFloat(s[0]), asFloat(s[1]), asFloat(s[2]));
    };
    SbVec3f origin = asVec3(args[1]);
    SbVec3f dir = asVec3(args[2]);
    float u, v;
    SbVec3f point;
    if (!ov->pick(pyToInt(args[0], "index"), origin, dir, u, v, point)) {
        return Py::None();
    }
    Py::Dict dict;
    Py::Tuple uv(2);
    uv.setItem(0, Py::Float(u));
    uv.setItem(1, Py::Float(v));
    dict.setItem("uv", uv);
    dict.setItem("point", vec3ToTuple(point));
    return dict;
}

Py::Object VRSessionPy::menuContentChanged(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (w && w->asyncRendererPtr()) {
        w->asyncRendererPtr()->menuContentChanged();
    }
    return Py::None();
}

Py::Object VRSessionPy::sceneContentChanged(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (w && w->asyncRendererPtr()) {
        w->asyncRendererPtr()->sceneContentChanged();
    }
    return Py::None();
}

Py::Object VRSessionPy::beginEdit(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w || !w->asyncRendererPtr()) {
        return Py::None();
    }
    if (args.size() != 1) {
        throw Py::ValueError("beginEdit(names) expected a sequence of object names");
    }
    Py::Sequence seq(args[0]);
    std::vector<std::string> names;
    for (Py::Sequence::size_type i = 0; i < seq.size(); i++) {
        names.push_back(static_cast<std::string>(Py::String(seq[i])));
    }
    w->vrBeginEdit(names);
    return Py::None();
}

Py::Object VRSessionPy::endEdit(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (w && w->asyncRendererPtr()) {
        w->vrEndEdit();
    }
    return Py::None();
}

Py::Object VRSessionPy::setPickHighlightEnabled(const Py::Tuple& args)
{
    bool enabled = true;
    if (args.size() > 0) {
        enabled = Py::Object(args[0]).isTrue();
    }
    CoinXRWidget* w = activeVrWidget();
    if (w && w->asyncRendererPtr()) {
        w->asyncRendererPtr()->setHighlightEnabled(enabled);
    }
    return Py::None();
}

Py::Object VRSessionPy::setBuilderRay(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w || !w->asyncRendererPtr()) {
        return Py::None();
    }
    if (args.size() != 1) {
        throw Py::ValueError("setBuilderRay(point) expected");
    }
    Py::Object arg(args[0]);
    if (arg.isNone()) {
        w->asyncRendererPtr()->setBuilderRay(nullptr, false);
        return Py::None();
    }
    Py::Sequence s(arg);
    if (s.size() != 3) {
        throw Py::ValueError("setBuilderRay point must be an (x, y, z) sequence");
    }
    float p[3];
    for (int i = 0; i < 3; i++) {
        p[i] = static_cast<float>(PyFloat_AsDouble(s[i].ptr()));
    }
    w->asyncRendererPtr()->setBuilderRay(p, true);
    return Py::None();
}

Py::Object VRSessionPy::rayState(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w || !w->asyncRendererPtr()) {
        return Py::None();
    }
    bool visible = false, clipped = false;
    float end[3] = {0.f, 0.f, 0.f};
    w->asyncRendererPtr()->getRayState(&visible, &clipped, end);
    Py::Dict dict;
    dict.setItem("visible", Py::Boolean(visible));
    dict.setItem("clipped", Py::Boolean(clipped));
    dict.setItem("end", vec3ToTuple(SbVec3f(end[0], end[1], end[2])));
    return dict;
}

Py::Object VRSessionPy::setModelScale(const Py::Tuple& args)
{
    if (args.size() != 1) {
        throw Py::ValueError("setModelScale(sf) expected");
    }
    double sf = PyFloat_AsDouble(args[0].ptr());
    CoinXRWidget* w = activeVrWidget();
    if (w) {
        w->vrSetModelScale(static_cast<float>(sf));
    }
    return Py::None();
}

Py::Object VRSessionPy::modelScale(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::Float(0.001);
    }
    return Py::Float(w->vrModelScale());
}

Py::Object VRSessionPy::guiRoot(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    SoSeparator* root = w ? w->vrGuiRoot() : nullptr;
    if (!root) {
        return Py::None();
    }
    // wrap the existing Coin node as a pivy object (same pattern as
    // View3DInventorPy::getSceneGraph)
    PyObject* proxy = Base::Interpreter()
                          .createSWIGPointerObj("pivy.coin", "SoSeparator *",
                                                static_cast<void*>(root), 1);
    root->ref();
    return Py::Object(proxy, true);
}

Py::Object VRSessionPy::pickRoot(const Py::Tuple&)
{
    CoinXRWidget* w = activeVrWidget();
    SoSeparator* root = w ? w->vrPickRoot() : nullptr;
    if (!root) {
        return Py::None();
    }
    PyObject* proxy = Base::Interpreter()
                          .createSWIGPointerObj("pivy.coin", "SoSeparator *",
                                                static_cast<void*>(root), 1);
    root->ref();
    return Py::Object(proxy, true);
}

Py::Object VRSessionPy::rayPick(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::None();
    }
    if (args.size() != 2) {
        throw Py::ValueError("rayPick(origin, direction) expected");
    }
    auto asVec3 = [](const Py::Object& o, const char* what) {
        Py::Sequence s(o);
        if (s.size() != 3) {
            throw Py::ValueError(std::string(what) + " must be an (x, y, z) sequence");
        }
        auto asFloat = [](const Py::Object& v) {
            PyObject* p = v.ptr();
            if (PyFloat_Check(p)) {
                return static_cast<float>(PyFloat_AsDouble(p));
            }
            if (PyLong_Check(p)) {
                return static_cast<float>(PyLong_AsLong(p));
            }
            throw Py::TypeError("expected numbers");
        };
        return SbVec3f(asFloat(s[0]), asFloat(s[1]), asFloat(s[2]));
    };
    SbVec3f origin = asVec3(args[0], "origin");
    SbVec3f direction = asVec3(args[1], "direction");
    if (direction.length() < 1e-12f) {
        throw Py::ValueError("direction must be a non-zero vector");
    }
    direction.normalize();
    SbVec3f hit, normal;
    std::string label;
    long long part = -1;
    bool isLine = false;
    if (!w->vrRayPick(origin, direction, hit, normal, &label, &part, &isLine)) {
        return Py::None();
    }
    Py::Dict dict;
    dict.setItem("point", vec3ToTuple(hit));
    dict.setItem("normal", vec3ToTuple(normal));
    if (!label.empty()) {
        dict.setItem("object", Py::String(label));
    }
    dict.setItem("part", Py::Long(part));
    dict.setItem("kind", Py::String(isLine ? "line" : "face"));
    return dict;
}

Py::Object VRSessionPy::gpuPick(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::None();
    }
    uint32_t id = 0;
    SbVec3f point, normal;
    std::string label;
    long long part = -1;
    bool isLine = false;
    if (!w->vrGpuPick(id, point, normal, label, &part, &isLine)) {
        return Py::None();
    }
    Py::Dict dict;
    dict.setItem("id", Py::Long(static_cast<long>(id)));
    dict.setItem("point", vec3ToTuple(point));
    dict.setItem("normal", vec3ToTuple(normal));
    if (!label.empty()) {
        dict.setItem("object", Py::String(label));
    }
    dict.setItem("part", Py::Long(part));
    dict.setItem("kind", Py::String(isLine ? "line" : "face"));
    return dict;
}

Py::Object VRSessionPy::triStats(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        return Py::None();
    }
    auto stats = w->vrTriStats();
    Py::List list;
    for (long v : stats) {
        list.append(Py::Long(v));
    }
    return list;
}

Py::Object VRSessionPy::setWorldTransform(const Py::Tuple& args)
{
    CoinXRWidget* w = activeVrWidget();
    if (!w) {
        throw Py::RuntimeError("no active VR session");
    }
    if (args.size() != 2) {
        throw Py::ValueError("setWorldTransform(translation, orientation) expected");
    }
    Py::Sequence t(args[0]);
    Py::Sequence q(args[1]);
    if (t.size() != 3 || q.size() != 4) {
        throw Py::ValueError("translation must be (x, y, z) and orientation (x, y, z, w)");
    }
    auto asFloat = [](const Py::Object& o) {
        PyObject* p = o.ptr();
        if (PyFloat_Check(p)) {
            return static_cast<float>(PyFloat_AsDouble(p));
        }
        if (PyLong_Check(p)) {
            return static_cast<float>(PyLong_AsLong(p));
        }
        throw Py::TypeError("expected numbers");
    };
    SbVec3f translation(asFloat(t[0]), asFloat(t[1]), asFloat(t[2]));
    SbRotation rotation(asFloat(q[0]), asFloat(q[1]), asFloat(q[2]), asFloat(q[3]));
    w->vrSetWorldTransform(translation, rotation);
    return Py::None();
}

#endif  // BUILD_OPENXR
