/**************************************************************************\
* Copyright (c) 2020 Adrian Przekwas <adrian.v.przekwas@gmail.com>
* Copyright (c) Bradley Austin Davis
*
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are
* met:
*
* Redistributions of source code must retain the above copyright notice,
* this list of conditions and the following disclaimer.
*
* Redistributions in binary form must reproduce the above copyright
* notice, this list of conditions and the following disclaimer in the
* documentation and/or other materials provided with the distribution.
*
* Neither the name of the copyright holder nor the names of its
* contributors may be used to endorse or promote products derived from
* this software without specific prior written permission.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
* "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
* LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
* A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
* HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
* SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
* LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
* DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
* THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
* (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
\**************************************************************************/

#ifndef GUI_CoinXRWidget
#define GUI_CoinXRWidget

#if BUILD_OPENXR

#define XR_USE_GRAPHICS_API_OPENGL//needed for xr::GraphicsRequirementsOpenGLKHR and xr::SwapchainImageOpenGLKHR
#if defined(WIN32)
#define XR_USE_PLATFORM_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#elif defined(__ANDROID__)
#define XR_USE_PLATFORM_ANDROID
#elif defined(__linux__)
#define XR_USE_PLATFORM_XLIB
#define XR_USE_PLATFORM_EGL
#include <X11/Xlib.h>
#include <GL/glx.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif

// X11/X.h macros (None, Success, Always, ...) clash with OpenXR enum enumerator names,
// so they must be undefined before including the OpenXR-Hpp headers.
#undef Bool
#undef CursorShape
#undef Expose
#undef KeyPress
#undef KeyRelease
#undef FocusIn
#undef FocusOut
#undef FontChange
#undef None
#undef Status
#undef Unsorted
#undef True
#undef False
#undef Complex
#undef Success
#undef Always
#undef Above
#undef Below

#include <3rdParty/openxr/openxr.hpp>

#undef Bool
#undef CursorShape
#undef Expose
#undef KeyPress
#undef KeyRelease
#undef FocusIn
#undef FocusOut
#undef FontChange
#undef None
#undef Status
#undef Unsorted
#undef True
#undef False
#undef Complex
#undef Success
#undef Always
#undef Above
#undef Below

#include <QApplication>
#include <QString>
#include <QOpenGLWidget>
#include <QOpenGLContext>
#include <QOffscreenSurface>
#include <QTimer>
#include <QElapsedTimer>
#include <QDebug>
#include <QThread>
#include <QOpenGLFunctions_4_5_Core>
#include <QKeyEvent>
#include <iostream>
#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#include <set>
#include <Inventor/SoDB.h>
#include <Inventor/SoInput.h>
#include <Inventor/SoSceneManager.h>
#include <Inventor/nodes/SoSeparator.h>
#include <Inventor/nodes/SoFrustumCamera.h>
#include <Inventor/nodes/SoDirectionalLight.h>
#include <Inventor/nodes/SoRotation.h>
#include <Inventor/nodes/SoTranslation.h>
#include <Inventor/nodes/SoScale.h>
#include <Inventor/nodes/SoCube.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Inventor/nodes/SoTransform.h>
#include <Inventor/nodes/SoMatrixTransform.h>
#include <Inventor/actions/SoRayPickAction.h>
#include <Inventor/actions/SoCallbackAction.h>
#include <Inventor/actions/SoSearchAction.h>
#include <Inventor/actions/SoGLRenderAction.h>
#include <Inventor/details/SoFaceDetail.h>
#include <Inventor/details/SoLineDetail.h>
#include <Inventor/SoPath.h>
#include <Inventor/actions/SoGLRenderAction.h>
#include <Inventor/SoPickedPoint.h>

namespace Gui { class VRQtOverlay; }

//QOpenGLWidget is a modern replacement for QGLWidget, it performs offscreen rendering
class CoinXRWidget  : public QOpenGLWidget , protected QOpenGLFunctions_4_5_Core
{
#if defined XR_USE_PLATFORM_XLIB
    Display* xDisplay = nullptr;
    GLXContext glxContext = nullptr;
    GLXDrawable glxDrawable = 0;
#endif

    SbViewportRegion vpReg;
    bool xrSessionStarted = false;
    SoSceneManager *m_sceneManager;
    SoSeparator *rootScene[2];
    SoFrustumCamera *camera[2];
    SoNode *scene;
    SoScale *modelScaleNode = nullptr;  // workplace mm->m scale (viewer subclass)
    SoSeparator *wSep;
    SoTranslation *camTrans[2];
    SoGroup *cGrp[2];
    SoGroup *sGrp[2];
    SoSeparator *con0Sep[2];
    SoSeparator *con1Sep[2];
    SoCube *conGizmo[2];
    SoSwitch *gizmoSwitch[2]; // wraps the fallback cube gizmo; hidden when a real
                              // controller model is shown (Python, Mod/VR/controllers.py)
    SoTranslation *conTrans[2];
    SoRotation *conRotat[2];
    SbRotation hmdrot;
    SbVec3f hmdpos;
    // SoMatrixTransform (not SoTransform): its matrix is used verbatim, while
    // SoTransform::setMatrix decomposes into fields which recompose as R*T
    SoMatrixTransform *worldTransform;
    SoSeparator *worldSep;   // worldTransform + document scene, child of wSep
    SbVec3f lastWorldPos {0.0f, 0.0f, 0.0f};   // cached T*R world transform (matrix-exact)
    SbRotation lastWorldRot = SbRotation::identity();
    QSurfaceFormat oldFormat;
    // GUI root (VR menus, picking ray visuals, labels) filled from Python (Mod/VR)
    // via Gui.VR.guiRoot(); added to both eyes' sGrp
    SoSeparator *conMenuSep;
    SoSeparator *vrPickSep;   // pickable VR helpers (line preview points, working plane),
                               // child of wSep so vrRayPick() sees them; stage space


    bool quit{ false };
    static const uint32_t hands = 2;
    uint32_t m_nRenderWidth;
    uint32_t m_nRenderHeight;
    uint32_t m_nScreenWidth;
    uint32_t m_nScreenHeight;
    constexpr static const float nearPlane = 0.01f;
    constexpr static const float farPlane = 10000.0f;
    struct GLFBO {
        GLuint id{ 0 };
        GLuint depthBuffer{ 0 };
    } fbo;
    // Offscreen rendering (same approach as freecad-xr-workbench): all XR rendering happens
    // in a dedicated QOpenGLContext on a QOffscreenSurface, shared with the preview widget's
    // context. The render loop is driven by a QTimer, so the XR frame rate is not limited by
    // the preview window's vsync. MSAA is done in a multisampled intermediate framebuffer,
    // resolved into the swapchain image.
    QOpenGLContext* xrContext = nullptr;
    QOffscreenSurface* offsSurface = nullptr;
    QTimer* xrTimer = nullptr;
    Gui::VRQtOverlay* vrOverlay = nullptr;  // Qt dock widgets rendered to textures in the XR scene

public:
    Gui::VRQtOverlay* vrOverlayPtr() { return vrOverlay; }

private:
    GLuint fboMsaa{ 0 };        // multisampled color+depth render target
    GLuint rboColorMsaa{ 0 };
    GLuint rboDepthStencilMsaa{ 0 };
    GLuint mirrorTexture{ 0 };  // single-sample copy of the XR image for the preview widget
    GLuint mirrorProg{ 0 };     // fullscreen-quad shader used by paintGL()
    GLint mirrorLocTex{ -1 };
    GLint mirrorLocEncode{ -1 };
    bool mirrorShaderReady{ false };
    bool windowFbChecked{ false };
    bool windowFbSrgb{ false };  // default framebuffer color encoding of the preview widget
    int msaaSamples = 8;
    bool mirrorEnabled = true;
    class VRAsyncRenderer* asyncRenderer = nullptr;  // async renderer (on by default, VR_ASYNC_RENDER=0 disables)
    std::vector<std::pair<SoNode*, int>> asyncMenuNodes;  // menu scenegraph -> renderer menu index
    GLuint asyncTex{ 0 };      // shared color texture: worker renders into it, main blits from it
    GLuint asyncDepthTex{ 0 }; // shared depth-stencil texture: worker writes it, the main
                               // thread depth-tests edit-mode geometry against it
    GLuint fboAsyncRead{ 0 };  // main-context FBO with asyncTex attached (blit source)
    // edit mode: paths (from the scene root) of the objects drawn live from their
    // Coin subtrees while the async renderer skips them during extraction
    std::vector<SoPath*> vrEditPaths;
    // retire-on-swap: after vrEndEdit() the edited objects keep being drawn live
    // until the re-extraction that returns them to the static batch swaps in
    // (renderedGeneration() passes this generation); 0 = no pending retire
    uint64_t vrEditRetireAfterGen = 0;
    bool vrReextractForce = false;  // beginEdit/endEdit force one re-extraction
    float vrEyeP[2][16] = {};  // per-eye projection matrices, column-major
    float vrEyeV[2][16] = {};  // per-eye view matrices, column-major
    float vrWorldM[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};  // locomotion world matrix
    long asyncFrames = 0;                             // frames rendered so far in async mode
    QElapsedTimer sceneReextractTimer;                // throttle for scene re-extraction
    int lastSceneChildCount = -1;                     // detects added/removed document objects
    xr::Instance instance;
    xr::SystemId systemId;
    xr::Session session;
    // environment blend mode selected at session start (see
    // selectEnvironmentBlendMode): opaque VR, or an AR passthrough mode
    // (alpha blend / additive) when the runtime offers one and the
    // AR_Mode preference allows it
    xr::EnvironmentBlendMode xrBlendMode{ xr::EnvironmentBlendMode::Opaque };
    bool arSessionActive = false;
    xr::FrameState frameState;
    xr::ActionSet actionSet;
    xr::Action poseAction, xLeverAction, yLeverAction, grabAction;
    xr::Action squeezeAction, aButton, bButton, menuButton; // generic extras, see vrBoundActions
    xr::Path handPaths[hands]; //avoid duplication af actions for both hands
    xr::Space handSpaces[hands];
    std::vector<xr::View> eyeViewStates;
    xr::DispatchLoaderDynamic dispatch;
    xr::GraphicsRequirementsOpenGLKHR graphicsRequirements;
    xr::SessionState sessionState{ xr::SessionState::Idle };
    xr::SwapchainCreateInfo swapchainCreateInfo;
    xr::Swapchain swapchain;
    std::vector<xr::SwapchainImageOpenGLKHR> swapchainImages;
    std::array<xr::CompositionLayerProjectionView, 2> projectionLayerViews;
    xr::CompositionLayerProjection projectionLayer{ {}, {}, 2, projectionLayerViews.data() };
    xr::Space& space{ projectionLayer.space };

    QElapsedTimer eTimer; //measure time of frame
    uint32_t primaryConId = 0; //left one one most systemes
    uint32_t secondaryConId = 1;

    std::vector<xr::CompositionLayerBaseHeader*> layersPointers;

    void prepareXrInstance();
    void prepareXrSystem();
    void prepareXrSession();
    void selectEnvironmentBlendMode();
    void prepareXrSwapchain();
    void prepareXrCompositionLayers();
    void prepareControls();
    void prepareScene();
    void createXrFramebuffers();
    void renderXrFrame();
    void makeXrCurrent();   // offscreen XR context if available, else the widget context
    void doneXrCurrent();
    bool startXrFrame();
    void endXrFrame();
    void pollXrEvents();
    void updateXrViews();
    void updateXrControls();
    void onSessionStateChanged(const xr::EventDataSessionStateChanged& sessionStateChangedEvent);

    void vrFillHeadSnapshot();
    void vrFillControllerSnapshot(uint32_t i, const SbVec3f& pos, const SbRotation& rot,
                                  bool poseActive);
    void vrFillActionMaps(uint32_t i,
                          const std::map<std::string, float>& analog,
                          const std::map<std::string, bool>& digital);
public:
    explicit CoinXRWidget();
    ~CoinXRWidget();
    virtual void setSceneGraph(SoNode *sceneGraph);
    void setBase(const SbVec3f &pos){basePosition=pos;}
    void setBackgroundColor(const SbColor &Col);
    void quitRendering();

    // Snapshot of the VR input state, refreshed every rendered frame by updateXrViews() /
    // updateXrControls() and readable from Python through the Gui.VR binding (VRSessionPy).
    // Names deliberately avoid "xr" so they do not clash with the pyopenxr module in Python.
    // Controller position/orientation are in OpenXR stage space (raw pose action values);
    // vrRayPick() works in scene (document) space, Mod/VR composes the two via the
    // world transform.
    struct VRControllerSnapshot {
        SbVec3f position;
        SbRotation orientation;
        bool poseActive = false;
        // Generic, name-keyed action state (future-proof: new buttons/axes only need a new
        // entry in vrBoundActions + a suggested binding, no Python API change).
        std::map<std::string, float> analogActions;  // e.g. "trigger", "squeeze", "stick_x"
        std::map<std::string, bool> digitalActions;  // e.g. "a", "b", "menu"
    };
    // One entry per OpenXR action bound in prepareControls(); filled generically each frame.
    struct VRBoundAction {
        std::string name;
        xr::Action action;
        bool isFloat;
    };
    std::vector<VRBoundAction> vrBoundActions;
    struct VRSnapshot {
        SbVec3f headPosition;
        SbRotation headOrientation;
        float fovLeft = 0.0f, fovRight = 0.0f, fovTop = 0.0f, fovBottom = 0.0f;
        VRControllerSnapshot controllers[2];
    };
    bool vrGetSnapshot(VRSnapshot& out);
    std::vector<std::pair<std::string, int>> vrPollEvents();
    void vrQueueEvents(const std::vector<std::pair<std::string, int>>& events); // for Gui.VR.simulateEvent
    void vrSetWorldTransform(const SbVec3f& translation, const SbRotation& rotation);
    void vrGetWorldTransform(SbVec3f& translation, SbRotation& rotation);
    // Pure query for Python-side interaction logic (teleport picking etc. in Mod/VR):
    // casts a ray through the world scene (wSep, which includes worldTransform) and
    // returns true with hitPoint set to the closest intersection, in world space.
    bool vrRayPick(const SbVec3f& origin, const SbVec3f& direction, SbVec3f& hitPoint,
                   SbVec3f& hitNormal, std::string* label = nullptr,
                   long long* part = nullptr, bool* isLine = nullptr);
    // async-render PoC: run SoCallbackAction over the world scene and return
    // {triangles, lines, points, uniqueObjects} to validate geometry extraction
    std::vector<long> vrTriStats();
    // async-render PoC: latest GPU-side pick (orthographic camera on the right-hand
    // ray); returns true with id + hit point in stage space when the ray hit something;
    // label receives the picked object label, part/isLine the face/line index
    bool vrGpuPick(uint32_t& id, SbVec3f& point, SbVec3f& normal, std::string& label,
                   long long* part = nullptr, bool* isLine = nullptr);
    // edit mode (async renderer only): the named objects are excluded from the
    // extracted static batch and drawn every frame from their live Coin subtrees on
    // the main thread (smooth builder/drag feedback without re-extraction);
    // vrEndEdit() re-extracts them into the static batch. No-op without the async
    // renderer (the standard Coin path already draws the live tree)
    void vrBeginEdit(const std::vector<std::string>& names);
    void vrEndEdit();
    void clearEditPaths();  // unref + clear vrEditPaths, reset the retire marker
    // GUI root separator (VR menus, ray visuals, labels) to be filled from Python
    // (Mod/VR) and exposed as Gui.VR.guiRoot(); nullptr when VR is off.
    SoSeparator* vrGuiRoot() { return xrSessionStarted ? conMenuSep : nullptr; }
    class VRAsyncRenderer* asyncRendererPtr() { return asyncRenderer; }
    SoSeparator* vrPickRoot() { return xrSessionStarted ? vrPickSep : nullptr; }
    // model scale node (mm -> m) of the XR workplace, owned by the viewer
    // subclass; the menu scale slider changes it via vrSetModelScale()
    void vrSetModelScaleNode(SoScale* node) { modelScaleNode = node; }
    // set the model scale (mm -> m); the async renderer re-extracts the scene
    // because the scale is baked into the extracted vertices
    void vrSetModelScale(float sf);
    float vrModelScale() const;
    // show/hide the fallback cube controller gizmos (hidden when real controller
    // models are drawn from Python)
    void vrSetGizmoVisible(bool visible);

protected:
    std::mutex vrMutex;
    VRSnapshot vrSnapshot;
    std::vector<std::pair<std::string, int>> vrEvents; // (event name, hand index) edge events

    SbVec3f    basePosition;
    SbRotation baseOrientation;

protected:
    void initializeGL();
    void paintGL();
    void resizeGL(int width, int height);
    SbColor BackgroundColor;
};

#endif //BUILD_OPENXR

#endif // GUI_CoinXRWidget
