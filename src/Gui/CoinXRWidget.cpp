/**************************************************************************\
* Copyright (c) 2020 Adrian Przekwas <adrian.v.przekwas@gmail.com>        *
* Copyright (c) Bradley Austin Davis                                      *
*                                                                         *
* All rights reserved.                                                    *
*                                                                         *
* Redistribution and use in source and binary forms, with or without      *
* modification, are permitted provided that the following conditions are  *
* met:                                                                    *
*                                                                         *
* Redistributions of source code must retain the above copyright notice,  *
* this list of conditions and the following disclaimer.                   *
*                                                                         *
* Redistributions in binary form must reproduce the above copyright       *
* notice, this list of conditions and the following disclaimer in the     *
* documentation and/or other materials provided with the distribution.    *
*                                                                         *
* Neither the name of the copyright holder nor the names of its           *
* contributors may be used to endorse or promote products derived from    *
* this software without specific prior written permission.                *
*                                                                         *
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS     *
* "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT       *
* LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR   *
* A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT    *
* HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,  *
* SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT        *
* LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,   *
* DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY   *
* THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT     *
* (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE   *
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.    *
\**************************************************************************/

#include "PreCompiled.h"
#include "CoinXRWidget.h"
#include "VRSessionPy.h"
#include "VRQtOverlay.h"
#include "VRAsyncRenderer.h"

#include "Base/Exception.h"
#include "Base/Parameter.h"
#include "App/Application.h"
#include "App/Document.h"
#include "Application.h"
#include "ViewProvider.h"

// VR preferences (User parameter:BaseApp/Preferences/Mod/VR), edited on the
// "VR" tab of Edit -> Preferences
static ParameterGrp::handle vrPrefs()
{
    return App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Mod/VR");
}
#include <Base/Console.h>
#include <Base/Interpreter.h>
#include <QGuiApplication>
#include <QImage>
#include <QOpenGLContext>

namespace {
// Newer OpenXR-Hpp no longer provides xr::for_each_side_index; iterate both eyes explicitly.
template<typename F>
void for_each_side_index(F&& f)
{
    f(uint32_t {0});
    f(uint32_t {1});
}
}  // namespace

// resolve the document object whose view-provider root node appears in the picked
// path -- the same object SoRayPickAction-based code reports via the picked path
static std::string objectLabelForPath(SoPath* path);

#if BUILD_OPENXR

#undef max

CoinXRWidget::CoinXRWidget() : QOpenGLWidget()
{
    vrOverlay = new Gui::VRQtOverlay();
    uint32_t flatScale = 2;
    QSurfaceFormat format;
    format = this->format();
    oldFormat = format;
    format.setSwapInterval(0); //Disable vsync, otherwise Qt would sync HMD with flat screen which is a lot slower in most cases
    // NB: keep a compatibility context. Coin's renderer relies on legacy GL (display lists,
    // glPushAttrib); in a core-profile context those are invalid and nothing but the clear
    // color gets drawn (plus "cc_glglue_instance(): Error when setting up the GL context").
    format.setProfile(QSurfaceFormat::OpenGLContextProfile::CompatibilityProfile);
    format.setRedBufferSize(8);
    format.setGreenBufferSize(8);
    format.setBlueBufferSize(8);
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    // No alpha channel on the preview window: the blit below copies the swapchain's alpha
    // (Coin clears with alpha 0), which made the preview window semi-transparent on Wayland.
    format.setAlphaBufferSize(0);
    format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    // NB: no MSAA on this widget. The preview is produced by glBlitFramebuffer from the XR
    // swapchain FBO into the widget's framebuffer, and blitting into a multisampled
    // framebuffer fails with GL_INVALID_OPERATION (preview stayed black). The XR swapchain
    // carries its own sample count; the flat preview does not need MSAA.
    // Set the format on this widget only. Calling QSurfaceFormat::setDefaultFormat() here would
    // change the global default after the shared context already exists, breaking GL context
    // sharing (Coin: "Error when setting up the GL context") for this and the main 3D view.
    setFormat(format);

    // Dedicated offscreen context for all XR rendering, sharing the global share context
    // (which the preview widget's context also shares). Rendering into an offscreen surface
    // decouples the XR frame rate from the preview window's swap interval / vsync.
    xrContext = new QOpenGLContext();
    xrContext->setFormat(format);
    xrContext->setShareContext(QOpenGLContext::globalShareContext());
    if (!xrContext->create()) {
        Base::Console().warning("CoinXRWidget: failed to create the offscreen XR GL context, falling back to the widget context \n");
        delete xrContext;
        xrContext = nullptr;
    } else {
        offsSurface = new QOffscreenSurface();
        offsSurface->setFormat(format);
        offsSurface->create();
        if (!offsSurface->isValid()) {
            Base::Console().warning("CoinXRWidget: failed to create the offscreen surface, falling back to the widget context \n");
            delete offsSurface;
            offsSurface = nullptr;
            delete xrContext;
            xrContext = nullptr;
        }
    }

    prepareXrInstance();
    prepareXrSystem();
    m_nScreenWidth = m_nRenderWidth / flatScale;
    m_nScreenHeight = m_nRenderHeight / flatScale;
    resize(static_cast<int>(m_nScreenWidth), static_cast<int>(m_nScreenHeight));
    // Session creation needs a current GL context, so it is deferred to initializeGL()
    // (called once the widget is shown and its OpenGL context exists).

    eTimer.start();

}

CoinXRWidget::~CoinXRWidget()
{
    if (asyncRenderer) {
        asyncRenderer->stop();
        delete asyncRenderer;
        asyncRenderer = nullptr;
    }
    if (xrTimer) {
        xrTimer->stop();
    }
    // GL objects were created in the offscreen XR context; destroy them there.
    makeXrCurrent();

    if (vrOverlay) {
        vrOverlay->releaseGL();
        delete vrOverlay;
        vrOverlay = nullptr;
    }

    for_each_side_index([&](uint32_t eyeIndex) {
        rootScene[eyeIndex]->unref();
    });

    if (fboMsaa != 0) {
        glDeleteFramebuffers(1, &fboMsaa);
        fboMsaa = 0;
    }
    if (fboAsyncRead != 0) {
        glDeleteFramebuffers(1, &fboAsyncRead);
        fboAsyncRead = 0;
    }
    if (asyncTex != 0) {
        glDeleteTextures(1, &asyncTex);
        asyncTex = 0;
    }
    if (asyncDepthTex != 0) {
        glDeleteTextures(1, &asyncDepthTex);
        asyncDepthTex = 0;
    }
    for (SoPath* p : vrEditPaths)
        p->unref();
    vrEditPaths.clear();
    if (rboColorMsaa != 0) {
        glDeleteRenderbuffers(1, &rboColorMsaa);
        rboColorMsaa = 0;
    }
    if (rboDepthStencilMsaa != 0) {
        glDeleteRenderbuffers(1, &rboDepthStencilMsaa);
        rboDepthStencilMsaa = 0;
    }
    if (mirrorTexture != 0) {
        glDeleteTextures(1, &mirrorTexture);
        mirrorTexture = 0;
    }

    if (fbo.id != 0) {
        glDeleteFramebuffers(1, &fbo.id);
        fbo.id = 0;
    }

    if (fbo.depthBuffer != 0) {
        glDeleteRenderbuffers(1, &fbo.depthBuffer);
        fbo.depthBuffer = 0;
    }

    if (swapchain) {
        swapchain.destroy();
        swapchain = nullptr;
    }

    if (session) {
        session.destroy();
        session = nullptr;
    }

    if (instance) {
        instance.destroy();
        instance = nullptr;
    }
    delete m_sceneManager;
    doneXrCurrent();
    if (xrContext) {
        delete xrContext;
        xrContext = nullptr;
    }
    if (offsSurface) {
        delete offsSurface;
        offsSurface = nullptr;
    }
    Base::Console().warning("OpenXR session closed \n");
}

void CoinXRWidget::setBackgroundColor(const SbColor &Col)
{
    BackgroundColor = Col;
}

void CoinXRWidget::setSceneGraph(SoNode *sceneGraph)
{
    worldSep->replaceChild(scene, sceneGraph);
    scene = sceneGraph;
}

void CoinXRWidget::resizeGL(int width, int height)
{
    int side = qMin(width, height);
    glViewport((width - side) / 2, (height - side) / 2, side, side);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, 0.0, 1000.0);
    glMatrixMode(GL_MODELVIEW);
}

void CoinXRWidget::initializeGL()
{
    makeCurrent();
    initializeOpenGLFunctions();

    if (!xrSessionStarted) {
        xrSessionStarted = true;
        // All XR rendering happens in the offscreen context (shared with this widget's
        // context). The render loop is a QTimer, so the XR frame rate is not limited by
        // this preview window's swap interval / vsync (same approach as freecad-xr-workbench).
        makeXrCurrent();
        prepareXrSession();
        // prepareXrSession() ends with doneXrCurrent(); make the XR context current again so
        // that the GL calls below and the SoSceneManager GL glue setup have a current context.
        makeXrCurrent();
        while (glGetError() != GL_NO_ERROR) {} // clear errors possibly left by XR session setup
        prepareXrSwapchain();
        prepareXrCompositionLayers();
        prepareControls();
        prepareScene();
        createXrFramebuffers();
        doneXrCurrent();
        makeCurrent(); // restore the widget context for paintGL

        xrTimer = new QTimer(this);
        connect(xrTimer, &QTimer::timeout, this, [this]() { renderXrFrame(); });
        xrTimer->start(0);
    }
}

void CoinXRWidget::createXrFramebuffers()
{
    // Called with the XR (offscreen) context current.
    glEnable(GL_MULTISAMPLE);
    const GLsizei w = static_cast<GLsizei>(m_nRenderWidth);
    const GLsizei h = static_cast<GLsizei>(m_nRenderHeight);

    msaaSamples = vrPrefs()->GetInt("MSAA", 8);
    GLint maxSamples = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
    if (maxSamples > 0 && msaaSamples > maxSamples) {
        msaaSamples = maxSamples;
    }

    // Multisampled intermediate render target; color format matches the swapchain so the
    // resolve blit below needs no format conversion.
    glGenRenderbuffers(1, &rboColorMsaa);
    glBindRenderbuffer(GL_RENDERBUFFER, rboColorMsaa);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaaSamples, GL_SRGB8_ALPHA8, w, h);

    glGenRenderbuffers(1, &rboDepthStencilMsaa);
    glBindRenderbuffer(GL_RENDERBUFFER, rboDepthStencilMsaa);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, msaaSamples, GL_DEPTH24_STENCIL8, w, h);

    glGenFramebuffers(1, &fboMsaa);
    glBindFramebuffer(GL_FRAMEBUFFER, fboMsaa);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rboColorMsaa);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rboDepthStencilMsaa);

    // Single-sample framebuffer: swapchain images are attached here as the resolve target.
    glGenRenderbuffers(1, &fbo.depthBuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, fbo.depthBuffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glGenFramebuffers(1, &fbo.id);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo.id);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo.depthBuffer);

    // Async renderer: the worker thread renders the extracted triangle soup into the
    // shared MSAA renderbuffers. Enabled by default (also in dev builds); set
    // VR_ASYNC_RENDER=0 to disable. qgetenv returns an empty array when the variable
    // is unset, and empty != "0", so the default is on.
    const QByteArray vrAsyncEnv = qgetenv("VR_ASYNC_RENDER");
    if (vrAsyncEnv != "0") {
        // Shared single-sample color texture: the worker renders into it (textures are
        // shared across contexts of a share group), the main thread blits it to the
        // swapchain via fboAsyncRead.
        glGenTextures(1, &asyncTex);
        glBindTexture(GL_TEXTURE_2D, asyncTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        // Shared depth-stencil texture: the worker writes scene depth into it and the
        // main thread depth-tests edit-mode geometry (drawn from the live Coin tree)
        // against it, so edited objects composite correctly with the static scene.
        glGenTextures(1, &asyncDepthTex);
        glBindTexture(GL_TEXTURE_2D, asyncDepthTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, w, h, 0, GL_DEPTH_STENCIL,
                     GL_UNSIGNED_INT_24_8, nullptr);
        glGenFramebuffers(1, &fboAsyncRead);
        glBindFramebuffer(GL_FRAMEBUFFER, fboAsyncRead);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, asyncTex, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, asyncDepthTex, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        asyncRenderer = new VRAsyncRenderer();
        asyncRenderer->setShareContext(xrContext);
        // AR passthrough: the worker clears to transparent black instead of
        // the opaque VR background so the camera image shows through
        asyncRenderer->setARMode(arSessionActive);
        // resolve picked primitive groups to the document object label at extraction
        // time (the picked path is only valid during traversal, so it is not stored)
        asyncRenderer->setPathLabelResolver(
            [](const SoPath* p) { return objectLabelForPath(const_cast<SoPath*>(p)); });
        // extract the document scene WITHOUT the world transform: the world matrix
        // is applied per frame as a shader uniform, so locomotion moves the world,
        // not the baked geometry
        asyncRenderer->setScene(scene, vpReg);
        asyncRenderer->setTarget(asyncTex, asyncDepthTex,
                                 static_cast<int>(m_nRenderWidth), static_cast<int>(m_nRenderHeight));
        // controller model (Inventor .iv), extracted once and drawn per hand pose
        {
            const std::string home = App::Application::getHomePath();
            asyncRenderer->loadControllerModel(
                (home + "/Mod/VR/Resources/controllers/right_con.iv").c_str());
        }
        asyncRenderer->start();
    }

    // Mirror texture: single-sample copy of the resolved XR image, drawn by paintGL() in the
    // preview widget (a textured quad is used because glBlitFramebuffer between FBOs owned by
    // two different shared contexts is not allowed on some implementations).
    glGenTextures(1, &mirrorTexture);
    glBindTexture(GL_TEXTURE_2D, mirrorTexture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void CoinXRWidget::renderXrFrame()
{
    if (quit || !xrSessionStarted) {
        return;
    }
    makeXrCurrent();
    pollXrEvents();
    if (vrOverlay) {
        vrOverlay->renderPending();  // re-render visible Qt widgets into their FBOs (throttled)
    }
    if (!quit && startXrFrame()) {
        updateXrViews();
        updateXrControls();
        if (frameState.shouldRender) {
            // Clear state pollution
            glUseProgram(0);
            while (glGetError() != GL_NO_ERROR) {}

            uint32_t swapchainIndex;

            swapchain.acquireSwapchainImage(xr::SwapchainImageAcquireInfo{}, &swapchainIndex);
            swapchain.waitSwapchainImage(xr::SwapchainImageWaitInfo{ xr::Duration::infinite() });

            if (asyncRenderer) {
                // async-render PoC: the worker thread draws both eyes from the extracted
                // triangle batch into the shared MSAA renderbuffers; the main thread only
                // computes the per-eye view-projection matrices and waits for the worker.
                // World transform (locomotion) is applied per frame on the view side,
                // not baked into the extracted geometry (scene is extracted without it).
                for_each_side_index([&](uint32_t eyeIndex) {
                    const auto& vs = eyeViewStates[eyeIndex];
                    const float n = nearPlane, f = farPlane;
                    const float l = n * tanf(vs.fov.angleLeft), r = n * tanf(vs.fov.angleRight);
                    const float t = n * tanf(vs.fov.angleUp), b = n * tanf(vs.fov.angleDown);
                    // glFrustum, column-major array
                    float P[16] = {};
                    P[0] = 2 * n / (r - l);
                    P[5] = 2 * n / (t - b);
                    P[8] = (r + l) / (r - l);
                    P[9] = (t + b) / (t - b);
                    P[10] = -(f + n) / (f - n);
                    P[11] = -1;
                    P[14] = -2 * f * n / (f - n);
                    // view matrix from the eye pose, column convention: V = [R^T | -R^T t]
                    const float qx = vs.pose.orientation.x, qy = vs.pose.orientation.y;
                    const float qz = vs.pose.orientation.z, qw = vs.pose.orientation.w;
                    const float px = vs.pose.position.x, py = vs.pose.position.y, pz = vs.pose.position.z;
                    const float R[9] = {
                        1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw),
                        2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw),
                        2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy)
                    };
                    float V[16] = {
                        R[0], R[1], R[2], 0,
                        R[3], R[4], R[5], 0,
                        R[6], R[7], R[8], 0,
                        -(R[0] * px + R[3] * py + R[6] * pz),
                        -(R[1] * px + R[4] * py + R[7] * pz),
                        -(R[2] * px + R[5] * py + R[8] * pz), 1
                    };
                    // vp = P * V, column-major
                    float m[16] = {};
                    for (int c = 0; c < 4; c++) {
                        for (int r = 0; r < 4; r++) {
                            for (int k = 0; k < 4; k++) {
                                m[c * 4 + r] += P[k * 4 + r] * V[c * 4 + k];
                            }
                        }
                    }
                    // keep P and V for the main-thread edit-mode rendering (Coin
                    // draws the edited objects with these matrices)
                    if (eyeIndex < 2) {
                        memcpy(vrEyeP[eyeIndex], P, sizeof(float) * 16);
                        memcpy(vrEyeV[eyeIndex], V, sizeof(float) * 16);
                    }

                    asyncRenderer->setEyeViewProj(static_cast<int>(eyeIndex), m);
                });
                // per-frame world transform goes to the renderer as a uniform-side
                // matrix (column convention: transpose of the Coin row-vector matrix)
                {
                    const SbMatrix wm = worldTransform->matrix.getValue();
                    float m[16];
                    for (int c = 0; c < 4; c++) {
                        for (int r = 0; r < 4; r++) {
                            m[c * 4 + r] = wm[c][r];
                        }
                    }
                    asyncRenderer->setWorldMatrix(m);
                    memcpy(vrWorldM, m, sizeof(float) * 16);
                }
                // controller poses in stage space, column-major (transpose of the
                // Coin row-vector matrix built from rotation + translation)
                for (int i = 0; i < 2; i++) {
                    const SbVec3f p = conTrans[i]->translation.getValue();
                    const SbRotation r = conRotat[i]->rotation.getValue();
                    SbMatrix cm;
                    cm.setRotate(r);
                    cm[3][0] = p[0];
                    cm[3][1] = p[1];
                    cm[3][2] = p[2];
                    float m[16];
                    for (int c = 0; c < 4; c++) {
                        for (int rr = 0; rr < 4; rr++) {
                            m[c * 4 + rr] = cm[c][rr];
                        }
                    }
                    asyncRenderer->setControllerPose(i, m);
                }
                // VR menus rendered by the worker: register named children of the GUI
                // root once, then feed per-frame visibility/pose read from the Coin
                // graph (menu_sep -> SoSwitch -> SoTransform)
                if (conMenuSep) {
                    for (int ci = 0; ci < conMenuSep->getNumChildren(); ci++) {
                        SoNode* child = conMenuSep->getChild(ci);
                        const char* nm = child->getName().getString();
                        if (!nm || strncmp(nm, "VRMenu", 6) != 0)
                            continue;
                        int idx = -1;
                        for (auto& mn : asyncMenuNodes) {
                            if (mn.first == child) {
                                idx = mn.second;
                                break;
                            }
                        }
                        if (idx < 0) {
                            idx = asyncRenderer->addMenuScene(child);
                            if (idx >= 0)
                                asyncMenuNodes.push_back({child, idx});
                        }
                        if (idx < 0)
                            continue;
                        bool vis = false;
                        float pm[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                        if (auto* sep = dynamic_cast<SoSeparator*>(child)) {
                            for (int k = 0; k < sep->getNumChildren(); k++) {
                                auto* sw = dynamic_cast<SoSwitch*>(sep->getChild(k));
                                if (!sw)
                                    continue;
                                vis = sw->whichChild.getValue() == SO_SWITCH_ALL;
                                for (int j = 0; j < sw->getNumChildren(); j++) {
                                    if (auto* tr = dynamic_cast<SoTransform*>(sw->getChild(j))) {
                                        // same layout as the controller pose above:
                                        // rotation block + translation in column 3
                                        // (SbMatrix operator* composes in reverse order,
                                        // so t * m would rotate the translation)
                                        SbMatrix m;
                                        m.setRotate(tr->rotation.getValue());
                                        const SbVec3f tv = tr->translation.getValue();
                                        m[3][0] = tv[0];
                                        m[3][1] = tv[1];
                                        m[3][2] = tv[2];
                                        for (int c = 0; c < 4; c++)
                                            for (int r = 0; r < 4; r++)
                                                pm[c * 4 + r] = m[c][r];
                                    }
                                }
                            }
                        }
                        asyncRenderer->setMenuPose(idx, pm);
                        asyncRenderer->setMenuVisible(idx, vis);
                    }
                    asyncRenderer->extractMenusIfDirty();
                }
                // stage-space helpers (working plane, line preview) are not part of the
                // document scene; extract them every 2nd frame so the worker can draw them
                asyncRenderer->setHelperScene(vrPickSep);
                if (asyncFrames % 2 == 0)
                    asyncRenderer->extractHelpers();
                // selection rays for both hands, in stage space (the worker draws
                // them with identity world); direction = controller -Z. The drawn
                // ray, the GPU picking (id pass, hit sphere, preselection) and the
                // menu pick are active only while that hand's trigger is held.
                // The worker's id pass only covers the document scene, so menu hits
                // are found here on the main thread (same SoRayPickAction the Python
                // menu logic uses) and handed to the worker, which clips the ray at
                // the menu and draws the hit sphere there. Only the menu scenegraphs
                // are picked -- the GUI root also holds the Coin picking ray (a line
                // lying exactly on the ray) and the controller models, which would
                // produce bogus hits at random distances along the ray
                for (int h = 0; h < 2; h++) {
                    const SbVec3f p = conTrans[h]->translation.getValue();
                    const SbRotation r = conRotat[h]->rotation.getValue();
                    SbVec3f d;
                    r.multVec(SbVec3f(0.0f, 0.0f, -1.0f), d);
                    const float o[3] = {p[0], p[1], p[2]};
                    const float dv[3] = {d[0], d[1], d[2]};
                    float trigger = 0.f;
                    {
                        std::lock_guard<std::mutex> lock(vrMutex);
                        const auto it = vrSnapshot.controllers[h].analogActions.find("trigger");
                        if (it != vrSnapshot.controllers[h].analogActions.end()) {
                            trigger = it->second;
                        }
                    }
                    const bool trig = trigger >= 0.5f;
                    asyncRenderer->setRay(h, o, dv, trig ? 10.0f : 0.0f);
                    asyncRenderer->setRayVisible(h, trig);
                    float hit[3] = {0.f, 0.f, 0.f};
                    bool hasHit = false;
                    float bestDist = 0.f;
                    if (trig && !asyncMenuNodes.empty()) {
                        // one action per menu node: repeated apply() on a single
                        // SoRayPickAction resets the previous result
                        for (auto& mn : asyncMenuNodes) {
                            SoRayPickAction pickAction(vpReg);
                            pickAction.setRay(p, d, 0.01f, 10.0f);
                            pickAction.apply(mn.first);
                            if (const SoPickedPoint* pp = pickAction.getPickedPoint()) {
                                const SbVec3f pt = pp->getPoint();
                                const float dist = (pt - p).length();
                                if (!hasHit || dist < bestDist) {
                                    bestDist = dist;
                                    hit[0] = pt[0];
                                    hit[1] = pt[1];
                                    hit[2] = pt[2];
                                    hasHit = true;
                                }
                            }
                        }
                    }
                    asyncRenderer->setRayHit(h, hit, hasHit);
                }
                if (asyncFrames == 0) {
                    // hand the scene to the extractor thread: it publishes geometry
                    // leaves progressively, so opening a big model does not freeze the UI
                    vpReg.setViewportPixels(0, 0, static_cast<short>(m_nRenderWidth) / 2,
                                            static_cast<short>(m_nRenderHeight));
                    asyncRenderer->setScene(scene, vpReg);
                    float headPos[3] = {0.f, 0.f, 0.f};
                    if (eyeViewStates.size() >= 2) {
                        headPos[0] = 0.5f * (eyeViewStates[0].pose.position.x + eyeViewStates[1].pose.position.x);
                        headPos[1] = 0.5f * (eyeViewStates[0].pose.position.y + eyeViewStates[1].pose.position.y);
                        headPos[2] = 0.5f * (eyeViewStates[0].pose.position.z + eyeViewStates[1].pose.position.z);
                    }
                    // tell the worker which scale this generation bakes, so the
                    // draw-time scale correction stays exact across re-extractions
                    asyncRenderer->setPendingBakedScale(vrModelScale());
                    asyncRenderer->setCurrentModelScale(vrModelScale());
                    asyncRenderer->startExtraction(scene, headPos, true);
                    lastSceneChildCount = scene && dynamic_cast<SoGroup*>(scene)
                        ? dynamic_cast<SoGroup*>(scene)->getNumChildren() : 0;
                    sceneReextractTimer.start();
                }
                else {
                    // the document can change while VR is active (cube/line builders,
                    // dragging): re-extract the scene, throttled so a continuously
                    // resized object does not saturate the extractor thread.
                    // While an edit session is active (vrEditPaths non-empty) the
                    // edited objects are drawn live from the Coin tree and no
                    // re-extraction runs at all -- it resumes when the edit ends
                    const int childCount = scene && dynamic_cast<SoGroup*>(scene) ? dynamic_cast<SoGroup*>(scene)->getNumChildren() : 0;
                    // beginEdit/endEdit force one re-extraction even while an edit
                    // session is active (drop the edited objects from / return them
                    // to the static batch); ordinary document changes are suppressed
                    // during the edit
                    const bool wantReextract = vrReextractForce
                        || ((asyncRenderer->sceneDirtyFlag() || childCount != lastSceneChildCount)
                            && vrEditPaths.empty());
                    if (wantReextract
                        && !asyncRenderer->sceneBusy()
                        && sceneReextractTimer.elapsed() >= 50) {
                        vrReextractForce = false;
                        sceneReextractTimer.restart();
                        lastSceneChildCount = childCount;
                        asyncRenderer->setPendingBakedScale(vrModelScale());
                        asyncRenderer->setCurrentModelScale(vrModelScale());
                        float headPos[3] = {0.f, 0.f, 0.f};
                        if (eyeViewStates.size() >= 2) {
                            headPos[0] = 0.5f * (eyeViewStates[0].pose.position.x + eyeViewStates[1].pose.position.x);
                            headPos[1] = 0.5f * (eyeViewStates[0].pose.position.y + eyeViewStates[1].pose.position.y);
                            headPos[2] = 0.5f * (eyeViewStates[0].pose.position.z + eyeViewStates[1].pose.position.z);
                        }
                        asyncRenderer->startExtraction(scene, headPos, true);
                    }
                }
                asyncRenderer->renderPublished();
                asyncRenderer->waitDone();
                // retire deferred live edit drawing once the re-extraction that
                // returned the edited objects to the static batch has swapped in
                if (vrEditRetireAfterGen != 0
                    && asyncRenderer->renderedGeneration() > vrEditRetireAfterGen) {
                    clearEditPaths();
                }
                asyncFrames++;

                // Edit mode: objects being edited are excluded from the extracted
                // batch, so draw them here from their live Coin subtrees, depth-tested
                // against the worker's scene depth (shared depth texture). The path
                // from the scene root applies the ancestor transforms (unit scale,
                // Body/App::Part placements); the locomotion world matrix goes on the
                // modelview stack, exactly like the worker's uWorld uniform.
                if (!vrEditPaths.empty()) {
                    glBindFramebuffer(GL_FRAMEBUFFER, fboAsyncRead);
                    glPushAttrib(GL_ALL_ATTRIB_BITS);
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(GL_LEQUAL);
                    glEnable(GL_BLEND);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glEnable(GL_SCISSOR_TEST);
                    // No coarse scene-action mutex: selection roots guard their
                    // per-action stack map internally (ActionStacksMutex), and
                    // the extractor thread only runs SoCallbackAction traversals
                    // (callback() virtuals), which never touch the contextMap /
                    // SelStack that this GLRender action uses.
                    for (uint32_t eyeIndex = 0; eyeIndex < 2; eyeIndex++) {
                        const int x0 = eyeIndex == 0 ? 0 : static_cast<int>(m_nRenderWidth) / 2;
                        const int vw = static_cast<int>(m_nRenderWidth) / 2;
                        const int vh = static_cast<int>(m_nRenderHeight);
                        glViewport(x0, 0, vw, vh);
                        glScissor(x0, 0, vw, vh);
                        SbViewportRegion eyeVp;
                        eyeVp.setViewportPixels(static_cast<short>(x0), 0,
                                                static_cast<short>(vw), static_cast<short>(vh));
                        SoGLRenderAction action(eyeVp);
                        action.setTransparencyType(SoGLRenderAction::BLEND);
                        glMatrixMode(GL_PROJECTION);
                        glPushMatrix();
                        glLoadMatrixf(vrEyeP[eyeIndex]);
                        glMatrixMode(GL_MODELVIEW);
                        glPushMatrix();
                        glLoadMatrixf(vrEyeV[eyeIndex]);
                        glMultMatrixf(vrWorldM);
                        // the edit subtrees contain no light nodes and Coin's default
                        // light model (PHONG) enables GL_LIGHTING without any active
                        // light, which renders black: set up a headlight manually
                        // (Coin does not touch GL_LIGHT0 when no light nodes are
                        // traversed). GL_NORMALIZE: the ancestor unit scale (mm->m)
                        // would otherwise shrink the normals to zero
                        glEnable(GL_LIGHTING);
                        glEnable(GL_LIGHT0);
                        glEnable(GL_NORMALIZE);
                        const GLfloat lightPos[4] = {0.f, 0.f, 1.f, 0.f};  // from the camera
                        const GLfloat lightDiffuse[4] = {0.7f, 0.7f, 0.7f, 1.f};
                        const GLfloat lightAmbient[4] = {0.25f, 0.25f, 0.25f, 1.f};
                        const GLfloat lightSpecular[4] = {0.f, 0.f, 0.f, 1.f};  // no specular clip
                        glLightfv(GL_LIGHT0, GL_POSITION, lightPos);
                        glLightfv(GL_LIGHT0, GL_DIFFUSE, lightDiffuse);
                        glLightfv(GL_LIGHT0, GL_AMBIENT, lightAmbient);
                        glLightfv(GL_LIGHT0, GL_SPECULAR, lightSpecular);
                        for (SoPath* p : vrEditPaths)
                            action.apply(p);
                        glPopMatrix();
                        glMatrixMode(GL_PROJECTION);
                        glPopMatrix();
                    }
                    glPopAttrib();
                }

                // Qt overlays on top of the worker-rendered image (main context, after done)
                glBindFramebuffer(GL_FRAMEBUFFER, fboAsyncRead);
                glViewport(0, 0, static_cast<GLsizei>(m_nRenderWidth), static_cast<GLsizei>(m_nRenderHeight));
                glEnable(GL_SCISSOR_TEST);
                if (vrOverlay) {
                    // the overlay projection is per-eye, so the GL viewport must be
                    // the eye's half too (scissor alone would crop each eye's
                    // full-width projection and the eyes would see different parts)
                    glScissor(0, 0, static_cast<int32_t>(m_nRenderWidth) / 2, static_cast<int32_t>(m_nRenderHeight));
                    glViewport(0, 0, static_cast<GLsizei>(m_nRenderWidth) / 2, static_cast<GLsizei>(m_nRenderHeight));
                    vrOverlay->drawEye(camera[0]);
                    glScissor(static_cast<int32_t>(m_nRenderWidth) / 2, 0, static_cast<int32_t>(m_nRenderWidth) / 2, static_cast<int32_t>(m_nRenderHeight));
                    glViewport(static_cast<GLsizei>(m_nRenderWidth) / 2, 0, static_cast<GLsizei>(m_nRenderWidth) / 2, static_cast<GLsizei>(m_nRenderHeight));
                    vrOverlay->drawEye(camera[1]);
                    glViewport(0, 0, static_cast<GLsizei>(m_nRenderWidth), static_cast<GLsizei>(m_nRenderHeight));
                }
                glDisable(GL_SCISSOR_TEST);
            }
            else {
            // render both eyes into the multisampled framebuffer
            glBindFramebuffer(GL_FRAMEBUFFER, fboMsaa);
            glViewport(0, 0, static_cast<GLsizei>(m_nRenderWidth), static_cast<GLsizei>(m_nRenderHeight));
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, static_cast<int32_t>(m_nRenderWidth) / 2, static_cast<int32_t>(m_nRenderHeight));
            vpReg.setViewportPixels(0, 0, static_cast<short>(m_nRenderWidth) / 2, static_cast<short>(m_nRenderHeight));
            m_sceneManager->setViewportRegion(vpReg);
            m_sceneManager->setSceneGraph(rootScene[0]);
            glEnable(GL_CULL_FACE);
            glEnable(GL_DEPTH_TEST);
            m_sceneManager->render();
            if (vrOverlay) {
                vrOverlay->drawEye(camera[0]);  // Qt widget overlays, depth-tested
            }
            glDisable(GL_CULL_FACE);
            glDisable(GL_DEPTH_TEST);
            glClearDepth(1.0);

            glScissor(static_cast<int32_t>(m_nRenderWidth) / 2, 0, static_cast<int32_t>(m_nRenderWidth) / 2, static_cast<int32_t>(m_nRenderHeight));
            vpReg.setViewportPixels(static_cast<short>(m_nRenderWidth) / 2, 0, static_cast<short>(m_nRenderWidth) / 2, static_cast<short>(m_nRenderHeight));
            m_sceneManager->setViewportRegion(vpReg);
            m_sceneManager->setSceneGraph(rootScene[1]);
            glEnable(GL_CULL_FACE);
            glEnable(GL_DEPTH_TEST);
            m_sceneManager->render();
            if (vrOverlay) {
                vrOverlay->drawEye(camera[1]);  // Qt widget overlays, depth-tested
            }
            glDisable(GL_CULL_FACE);
            glDisable(GL_DEPTH_TEST);
            glClearDepth(1.0);
            glDisable(GL_SCISSOR_TEST);
            }

            // Force alpha to 1 (alpha-only clear, RGB untouched): Coin clears the scene with
            // alpha 0 (SoSceneManager::setBackgroundColor uses SbColor4f(color, 0)) and the
            // resolve below copies alpha into the swapchain image / mirror texture.
            // Skipped in AR sessions: alpha blend needs the background alpha to stay 0
            // so the passthrough camera image shows through (additive ignores alpha).
            if (!arSessionActive) {
                if (asyncRenderer) {
                    glBindFramebuffer(GL_FRAMEBUFFER, fboAsyncRead);
                }
                glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
                glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            }

            // resolve the MSAA framebuffer into the swapchain image
            glBindFramebuffer(GL_FRAMEBUFFER, fbo.id);
            glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, swapchainImages[swapchainIndex].image, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, asyncRenderer ? fboAsyncRead : fboMsaa);
            glBlitFramebuffer(
                        0, 0, static_cast<int>(m_nRenderWidth), static_cast<int>(m_nRenderHeight),
                        0, 0, static_cast<int>(m_nRenderWidth), static_cast<int>(m_nRenderHeight),
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);

            if (!asyncRenderer) {
                const char* coinShot = getenv("COIN_SHOT");
                if (coinShot && coinShot[0]) {
                    std::vector<unsigned char> buf(static_cast<size_t>(m_nRenderWidth) * m_nRenderHeight * 4);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo.id);
                    glReadPixels(0, 0, m_nRenderWidth, m_nRenderHeight, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
                    QImage img(buf.data(), m_nRenderWidth, m_nRenderHeight, QImage::Format_RGBA8888);
                    img.mirrored(false, true).save(QString::fromUtf8(coinShot));
                }
            }


            // copy the resolved image into the mirror texture for the preview widget
            if (mirrorEnabled) {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo.id);
                glBindTexture(GL_TEXTURE_2D, mirrorTexture);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                    static_cast<GLsizei>(m_nRenderWidth), static_cast<GLsizei>(m_nRenderHeight));
                glBindTexture(GL_TEXTURE_2D, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
            }
            Q_ASSERT(!glGetError());
            swapchain.releaseSwapchainImage(xr::SwapchainImageReleaseInfo{});

        }
        qint64 et = eTimer.nsecsElapsed();
        eTimer.restart();

        if (et > 0)
        {
            qint64 frt = 1000000000 / et;
            this->setWindowTitle(QString::fromStdString("FreeCAD OpenXR - Framerate: ") + QString::number(frt) + QString::fromStdString(" FPS"));
        }
        endXrFrame();
        // frame pacing: wake at the display cadence reported by the runtime
        // (predictedDisplayPeriod) minus a small safety margin, instead of
        // spinning the 0 ms timer as fast as possible and missing vsyncs
        const qint64 periodNs = frameState.predictedDisplayPeriod.get();
        const qint64 marginNs = 2000000; // 2 ms
        if (periodNs > marginNs) {
            xrTimer->setInterval(static_cast<int>((periodNs - marginNs) / 1000000));
        } else {
            xrTimer->setInterval(0);
        }
        if (mirrorEnabled) {
            update(); //schedule preview repaint (paintGL draws mirrorTexture)
        }
    }
    doneXrCurrent();
}

void CoinXRWidget::paintGL()
{
    // The XR image is rendered offscreen by renderXrFrame(); here we only draw the mirror
    // texture as a fullscreen quad. The mirror texture is sRGB-encoded like the swapchain
    // the HMD receives; sampling it decodes to linear, so on a linear (non-sRGB) window
    // framebuffer the shader re-encodes to sRGB to match the VR view (on an sRGB window
    // GL_FRAMEBUFFER_SRGB does the encoding instead).
    glViewport(0, 0, width(), height());
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (mirrorTexture == 0)
        return;

    if (!windowFbChecked) {
        windowFbChecked = true;
        GLint enc = 0;
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &enc);
        windowFbSrgb = (enc == GL_SRGB);
    }
    if (!mirrorShaderReady) {
        static const char* kVert = R"GLSL(#version 120
attribute vec2 aPos;
attribute vec2 aUv;
varying vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }
)GLSL";
        static const char* kFrag = R"GLSL(#version 120
uniform sampler2D uTex;
uniform int uEncodeSrgb;
varying vec2 vUv;
vec3 srgbEncode(vec3 c) {
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, step(0.0031308, c));
}
void main() {
    vec4 c = texture2D(uTex, vUv);
    if (uEncodeSrgb == 1)
        c.rgb = srgbEncode(clamp(c.rgb, 0.0, 1.0));
    gl_FragColor = c;
}
)GLSL";
        auto compile = [this](GLenum type, const char* src) {
            GLuint s = glCreateShader(type);
            glShaderSource(s, 1, &src, nullptr);
            glCompileShader(s);
            GLint ok = 0;
            glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[512] = {};
                glGetShaderInfoLog(s, sizeof(log), nullptr, log);
                qWarning("CoinXRWidget: mirror shader compile failed: %s", log);
                glDeleteShader(s);
                return 0u;
            }
            return s;
        };
        GLuint vs = compile(GL_VERTEX_SHADER, kVert);
        GLuint fs = compile(GL_FRAGMENT_SHADER, kFrag);
        if (vs && fs) {
            mirrorProg = glCreateProgram();
            glAttachShader(mirrorProg, vs);
            glAttachShader(mirrorProg, fs);
            glLinkProgram(mirrorProg);
            GLint ok = 0;
            glGetProgramiv(mirrorProg, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[512] = {};
                glGetProgramInfoLog(mirrorProg, sizeof(log), nullptr, log);
                qWarning("CoinXRWidget: mirror program link failed: %s", log);
                glDeleteProgram(mirrorProg);
                mirrorProg = 0;
            }
            else {
                mirrorLocTex = glGetUniformLocation(mirrorProg, "uTex");
                mirrorLocEncode = glGetUniformLocation(mirrorProg, "uEncodeSrgb");
            }
        }
        glDeleteShader(vs);
        glDeleteShader(fs);
        mirrorShaderReady = true;
    }
    if (mirrorProg == 0)
        return;

    if (windowFbSrgb)
        glEnable(GL_FRAMEBUFFER_SRGB);  // sRGB window: GL encodes linear fragments on write
    else
        glDisable(GL_FRAMEBUFFER_SRGB);
    glUseProgram(mirrorProg);
    glUniform1i(mirrorLocTex, 0);
    glUniform1i(mirrorLocEncode, windowFbSrgb ? 0 : 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, mirrorTexture);
    static const float pos[8] = {-1.f, -1.f,  1.f, -1.f,  1.f, 1.f,  -1.f, 1.f};
    static const float uv[8]  = { 0.f,  0.f,  1.f,  0.f,  1.f, 1.f,   0.f, 1.f};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    if (windowFbSrgb)
        glDisable(GL_FRAMEBUFFER_SRGB);
}

void CoinXRWidget::makeXrCurrent()
{
    if (xrContext && offsSurface) {
        xrContext->makeCurrent(offsSurface);
    } else {
        makeCurrent();
    }
}

void CoinXRWidget::doneXrCurrent()
{
    if (xrContext && offsSurface) {
        xrContext->doneCurrent();
    } else {
        doneCurrent();
    }
}

void CoinXRWidget::prepareXrInstance()
{
    std::unordered_map<std::string, xr::ExtensionProperties> discoveredExtensions;
    for (const auto& extensionProperties : xr::enumerateInstanceExtensionPropertiesToVector(nullptr)) {
        discoveredExtensions.emplace(extensionProperties.extensionName, extensionProperties);
    }

    std::vector<const char*> requestedExtensions;
    if (0 == discoveredExtensions.count(XR_KHR_OPENGL_ENABLE_EXTENSION_NAME)) {
        std::stringstream str;
        str << "Required Graphics API extension not available: " << XR_KHR_OPENGL_ENABLE_EXTENSION_NAME << std::ends;
        throw Base::TypeError(str.str());
    }
    requestedExtensions.push_back(XR_KHR_OPENGL_ENABLE_EXTENSION_NAME);
#if defined(Q_OS_LINUX)
    // On Wayland the session uses an EGL context, which Monado provides via XR_MNDX_egl_enable
    // (same as the freecad-xr-workbench/pyopenxr).
    if (QGuiApplication::platformName() == QLatin1String("wayland")
        && discoveredExtensions.count(XR_MNDX_EGL_ENABLE_EXTENSION_NAME)) {
        requestedExtensions.push_back(XR_MNDX_EGL_ENABLE_EXTENSION_NAME);
    }
#endif

    xr::InstanceCreateInfo ici{ {},
                                { "FreeCAD_XR", 0, "openXrSamples", 0, xr::Version::current() },
                                0,
                                nullptr,
                                static_cast<uint32_t>(requestedExtensions.size()),
                requestedExtensions.data() };

    // Create the actual instance
    instance = xr::createInstance(ici);

    // Having created the instance, the very first thing to do is populate the dynamic dispatch, loading
    // all the available functions from the runtime
    dispatch = xr::DispatchLoaderDynamic::createFullyPopulated(instance, &xrGetInstanceProcAddr);
}

void CoinXRWidget::prepareXrSystem()
{

    // We want to create an HMD example, so we ask for a runtime that supposts that form factor
    // and get a response in the form of a systemId
    systemId = instance.getSystem(xr::SystemGetInfo{ xr::FormFactor::HeadMountedDisplay });

    // Find out what view configurations we have available
    {
        auto viewConfigTypes = instance.enumerateViewConfigurationsToVector(systemId);
        auto viewConfigType = viewConfigTypes[0];
        if (viewConfigType != xr::ViewConfigurationType::PrimaryStereo) {
            throw std::runtime_error("Example only supports stereo-based HMD rendering");
        }

    }
    std::vector<xr::ViewConfigurationView> viewConfigViews =
            instance.enumerateViewConfigurationViewsToVector(systemId, xr::ViewConfigurationType::PrimaryStereo);

    if (viewConfigViews.size() != 2) {
        throw std::runtime_error("Unexpected number of view configurations");
    }

    if (viewConfigViews[0].recommendedImageRectHeight != viewConfigViews[1].recommendedImageRectHeight) {
        throw std::runtime_error("Per-eye images have different recommended heights");
    }

    m_nRenderWidth = viewConfigViews[0].recommendedImageRectWidth * 2; //renderTargetSize = { viewConfigViews[0].recommendedImageRectWidth, viewConfigViews[0].recommendedImageRectHeight };
    m_nRenderHeight = viewConfigViews[0].recommendedImageRectHeight;

    graphicsRequirements = instance.getOpenGLGraphicsRequirementsKHR(systemId, dispatch);
}
void CoinXRWidget::selectEnvironmentBlendMode()
{
    // AR passthrough (same approach as the freecad-xr-workbench): the runtime
    // must offer an AR blend mode -- alpha blend (prefered, needs the alpha
    // channel) or additive (black renders as transparent). The AR_Mode
    // preference is tri-state: -1/unset = auto (on only when an AR blend mode
    // is available), 0 = off, 1 = force on (falls back to opaque VR with a
    // warning when the runtime cannot do AR).
    const auto modes = instance.enumerateEnvironmentBlendModesToVector(
        systemId, xr::ViewConfigurationType::PrimaryStereo);
    const bool hasAlpha = std::find(modes.begin(), modes.end(),
                                    xr::EnvironmentBlendMode::AlphaBlend) != modes.end();
    const bool hasAdditive = std::find(modes.begin(), modes.end(),
                                       xr::EnvironmentBlendMode::Additive) != modes.end();
    const int pref = vrPrefs()->GetInt("AR_Mode", -1);
    const bool wantAR = pref < 0 ? (hasAlpha || hasAdditive) : (pref > 0);
    // spec: the mode passed to xrEndFrame must be one of the enumerated
    // values -- fall back within the list, not to a hardcoded Opaque
    const bool hasOpaque = std::find(modes.begin(), modes.end(),
                                     xr::EnvironmentBlendMode::Opaque) != modes.end();
    xrBlendMode = hasOpaque ? xr::EnvironmentBlendMode::Opaque
                            : (modes.empty() ? xr::EnvironmentBlendMode::Opaque : modes[0]);
    arSessionActive = false;
    if (wantAR && hasAlpha) {
        xrBlendMode = xr::EnvironmentBlendMode::AlphaBlend;
        arSessionActive = true;
    }
    else if (wantAR && hasAdditive) {
        xrBlendMode = xr::EnvironmentBlendMode::Additive;
        arSessionActive = true;
    }
    else if (wantAR) {
        qWarning("CoinXRWidget: AR mode requested but the runtime offers no AR blend mode"
                 " (alpha blend / additive); falling back to opaque VR");
    }
    qWarning("CoinXRWidget: %d environment blend mode(s) available, selected: %s",
             static_cast<int>(modes.size()),
             arSessionActive
                 ? (xrBlendMode == xr::EnvironmentBlendMode::AlphaBlend
                        ? "alpha blend (AR passthrough)"
                        : "additive (AR passthrough)")
                 : "opaque (VR)");
}

void CoinXRWidget::prepareXrSession()
{
    selectEnvironmentBlendMode();
    xr::SessionCreateInfo sci{ {}, systemId };

#if defined XR_USE_PLATFORM_WIN32
    xr::GraphicsBindingOpenGLWin32KHR graphicsBinding{ wglGetCurrentDC(), wglGetCurrentContext() };
    sci.next = &graphicsBinding;
#endif

#if defined XR_USE_PLATFORM_EGL && defined(Q_OS_LINUX)
    // On a Wayland session Qt uses an EGL context, so the GLX (Xlib) binding cannot be used.
    // Use Monado's XR_MNDX_egl_enable binding instead (same as the freecad-xr-workbench/pyopenxr).
    if (QGuiApplication::platformName() == QLatin1String("wayland")) {
        makeXrCurrent(); // the XR session is bound to the offscreen context
        EGLDisplay eglDisplay = eglGetCurrentDisplay();
        EGLContext eglContext = eglGetCurrentContext();
        if (!eglDisplay || !eglContext) {
            throw std::runtime_error("No current EGL display/context for the XR session");
        }
        EGLConfig eglConfig = nullptr;
        EGLint configId = 0;
        if (eglQueryContext(eglDisplay, eglContext, EGL_CONFIG_ID, &configId)) {
            EGLint n = 0;
            eglGetConfigs(eglDisplay, nullptr, 0, &n);
            if (n > 0) {
                std::vector<EGLConfig> configs(static_cast<size_t>(n));
                eglGetConfigs(eglDisplay, configs.data(), n, &n);
                for (EGLConfig c : configs) {
                    EGLint id = 0;
                    if (eglGetConfigAttrib(eglDisplay, c, EGL_CONFIG_ID, &id) && id == configId) {
                        eglConfig = c;
                        break;
                    }
                }
            }
        }
        xr::GraphicsBindingEGLMNDX graphicsBinding{
            reinterpret_cast<PFN_xrEglGetProcAddressMNDX>(&eglGetProcAddress),
            eglDisplay,
            eglConfig,
            eglContext };
        sci.next = &graphicsBinding;
        session = instance.createSession(sci);
        auto referenceSpaces = session.enumerateReferenceSpacesToVector();
        space = session.createReferenceSpace(xr::ReferenceSpaceCreateInfo(xr::ReferenceSpaceType::Stage, xr::Posef()));
        auto swapchainFormats = session.enumerateSwapchainFormatsToVector();
        doneXrCurrent();
        return;
    }
#endif

    //https://www.khronos.org/registry/OpenXR/specs/1.0/man/html/XrGraphicsBindingOpenGLXlibKHR.html
#if defined XR_USE_PLATFORM_XLIB

    makeXrCurrent(); // the XR session is bound to the offscreen context

    uint32_t visualid = 0;
    GLXFBConfig glxFBConfig = nullptr;
    xDisplay = XOpenDisplay(nullptr);
    //Display* xDisplay = XOpenDisplay(nullptr);
    int xScreen = XDefaultScreen(xDisplay);
    glxContext = glXGetCurrentContext();
    //GLXContext glxContext = glXGetCurrentContext();
    glxDrawable = glXGetCurrentDrawable();
    //GLXDrawable glxDrawable = glXGetCurrentDrawable();


    /*To render using OpenGL into a GLX drawable, you must determine the appropriate GLXFBConfig that supports the rendering features your application requires. glXChooseFBConfig returns a GLXFBConfig matching the required attributes or NULL if no match is found. A complete list of GLXFBConfigs supported by a server can be obtained by calling glXGetFBConfigs. Attributes of a particular GLXFBConfig can be queried by calling glXGetFBConfigAttrib. */
    int fbConfigCount = 0;
    GLXFBConfig *fbConfigs = glXGetFBConfigs(xDisplay, xScreen, &fbConfigCount);


    if (fbConfigCount == 0) {
        throw std::runtime_error("No valid framebuffer configurations found");
    }

    int value;
    for (int i = 0; i < fbConfigCount; i++) {
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_FBCONFIG_ID, &value);
        if (value == 0) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_VISUAL_ID, &value);
        if (value == 0) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_DOUBLEBUFFER, &value);
        if (value == 0) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_RENDER_TYPE, &value);
        if ((value & GLX_RGBA_BIT) == 0) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_DRAWABLE_TYPE, &value);
        if ((value & GLX_WINDOW_BIT) == 0) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_RED_SIZE, &value);
        if (value != 8) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_GREEN_SIZE, &value);
        if (value != 8) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_BLUE_SIZE, &value);
        if (value != 8) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_ALPHA_SIZE, &value);
        if (value != 8) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_DEPTH_SIZE, &value);
        if (value != 24) {
            continue;
        }
        glXGetFBConfigAttrib(xDisplay, fbConfigs[i], GLX_VISUAL_ID, &value);
        visualid = static_cast<uint32_t>(value);
        glxFBConfig = fbConfigs[i];
        std::cout << "Visual id: " <<  value << std::endl;
        break;
    }

    xr::GraphicsBindingOpenGLXlibKHR graphicsBinding { xDisplay,
                visualid,
                glxFBConfig,
                glxDrawable,
                glxContext };

#endif

    sci.next = &graphicsBinding;
    session = instance.createSession(sci);

    auto referenceSpaces = session.enumerateReferenceSpacesToVector();
    //space = session.createReferenceSpace(xr::ReferenceSpaceCreateInfo(xr::ReferenceSpaceType::Local, xr::Posef())); //better for seated
    space = session.createReferenceSpace(xr::ReferenceSpaceCreateInfo(xr::ReferenceSpaceType::Stage, xr::Posef())); //better for room-scale, origin in the middle of the floor

    auto swapchainFormats = session.enumerateSwapchainFormatsToVector();
    doneXrCurrent();
}
void CoinXRWidget::prepareXrSwapchain()
{
        // spec: the swapchain format must be chosen from
        // xrEnumerateSwapchainFormats. GL_SRGB8_ALPHA8 (sRGB + alpha) stays
        // the preference -- it is what the rendering assumes and it carries
        // the alpha channel AR alpha blending needs. When the runtime does
        // not offer it, AR sessions fall back to another alpha-capable
        // format, otherwise the first enumerated one is used.
        const auto formats = session.enumerateSwapchainFormatsToVector();
        const auto hasFormat = [&](int64_t f) {
            return std::find(formats.begin(), formats.end(), f) != formats.end();
        };
        int64_t format = static_cast<int64_t>(GL_SRGB8_ALPHA8);
        if (!hasFormat(format)) {
            format = formats.empty() ? static_cast<int64_t>(GL_SRGB8_ALPHA8) : formats[0];
            if (arSessionActive) {
                for (int64_t f : { static_cast<int64_t>(GL_RGBA8),
                                   static_cast<int64_t>(GL_RGBA16F),
                                   static_cast<int64_t>(GL_RGB10_A2) }) {
                    if (hasFormat(f)) {
                        format = f;
                        break;
                    }
                }
            }
        }
        swapchainCreateInfo.usageFlags = xr::SwapchainUsageFlagBits::TransferDst;
        swapchainCreateInfo.format = format;
        swapchainCreateInfo.sampleCount = 1;
        swapchainCreateInfo.arraySize = 1;
        swapchainCreateInfo.faceCount = 1;
        swapchainCreateInfo.mipCount = 1;
        swapchainCreateInfo.width = m_nRenderWidth;
        swapchainCreateInfo.height = m_nRenderHeight;
        swapchain = session.createSwapchain(swapchainCreateInfo);
        swapchainImages = swapchain.enumerateSwapchainImagesToVector<xr::SwapchainImageOpenGLKHR>();

}
void CoinXRWidget::prepareXrCompositionLayers()
{
    //session.getReferenceSpaceBoundsRect(xr::ReferenceSpaceType::Local, bounds);
    // spec: without XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT the
    // runtime ignores the layer's alpha channel and treats the layer as
    // opaque -- alpha-blend passthrough would not show the camera image.
    // (Additive blend ignores alpha by definition, so the flag is only
    // needed for alpha blend.)
    if (arSessionActive && xrBlendMode == xr::EnvironmentBlendMode::AlphaBlend)
        projectionLayer.layerFlags = xr::CompositionLayerFlagBits::BlendTextureSourceAlpha;
    projectionLayer.viewCount = 2;
    projectionLayer.views = projectionLayerViews.data();
    layersPointers.push_back(&projectionLayer);
    // Finish setting up the layer submission
    for_each_side_index([&](uint32_t eyeIndex) {
        auto& layerView = projectionLayerViews[eyeIndex];
        layerView.subImage.swapchain = swapchain;
        layerView.subImage.imageRect.extent = xr::Extent2Di(static_cast<int32_t>(m_nRenderWidth) / 2, static_cast<int32_t>(m_nRenderHeight));
        if (eyeIndex == 1) {
            layerView.subImage.imageRect.offset.x = layerView.subImage.imageRect.extent.width;
        }
    });
}

void CoinXRWidget::prepareControls()
{

    xr::ActionSetCreateInfo actionSetInfo{ };
    actionSetInfo.priority = 0;
    actionSetInfo.type = xr::StructureType::ActionSetCreateInfo;
    actionSetInfo.next = nullptr;
    strcpy(actionSetInfo.actionSetName, "baseactionset");
    strcpy(actionSetInfo.localizedActionSetName, "Base Action Set");

    actionSet = instance.createActionSet(actionSetInfo);

    xr::DispatchLoaderDynamic dispatch{ instance }; //exposes all the core functionality and all the known extensions

    dispatch.xrStringToPath(instance, "/user/hand/left", handPaths[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right", handPaths[1].put());

    xr::ActionCreateInfo actionInfo { };
    actionInfo.next = nullptr;
    actionInfo.actionType = xr::ActionType::PoseInput; //XR_ACTION_TYPE_POSE_INPUT
    strcpy(actionInfo.actionName, "hand_pose");
    strcpy(actionInfo.localizedActionName, "Hand Pose");
    actionInfo.countSubactionPaths = hands;
    actionInfo.subactionPaths = handPaths;
    poseAction = actionSet.createAction(actionInfo);

    actionInfo.actionType = xr::ActionType::FloatInput; //XR_ACTION_TYPE_FLOAT_INPUT
    strcpy(actionInfo.actionName, "x_lever");
    strcpy(actionInfo.localizedActionName, "Move a lever left or right");
    xLeverAction = actionSet.createAction(actionInfo);

    strcpy(actionInfo.actionName, "y_lever");
    strcpy(actionInfo.localizedActionName, "Move a lever forward or backward");
    yLeverAction = actionSet.createAction(actionInfo);

    strcpy(actionInfo.actionName, "triggergrab");
    strcpy(actionInfo.localizedActionName, "Grab Object with Trigger Button");
    grabAction = actionSet.createAction(actionInfo);

    // Additional generic actions. They are exposed to Python by name through
    // Gui.VR.controllerState()["actions"] (see vrBoundActions below), so new buttons
    // only need an entry here plus a suggested binding -- no Python API change.
    actionInfo.actionType = xr::ActionType::FloatInput;
    strcpy(actionInfo.actionName, "squeeze");
    strcpy(actionInfo.localizedActionName, "Squeeze/grip value");
    squeezeAction = actionSet.createAction(actionInfo);

    actionInfo.actionType = xr::ActionType::BooleanInput;
    strcpy(actionInfo.actionName, "a");
    strcpy(actionInfo.localizedActionName, "A button");
    aButton = actionSet.createAction(actionInfo);

    strcpy(actionInfo.actionName, "b");
    strcpy(actionInfo.localizedActionName, "B button");
    bButton = actionSet.createAction(actionInfo);

    strcpy(actionInfo.actionName, "menu");
    strcpy(actionInfo.localizedActionName, "Menu/system button");
    menuButton = actionSet.createAction(actionInfo);

    // registry of all bound actions, read generically into the VR snapshot each frame
    vrBoundActions.clear();
    vrBoundActions.push_back({"stick_x", xLeverAction, true});
    vrBoundActions.push_back({"stick_y", yLeverAction, true});
    vrBoundActions.push_back({"trigger", grabAction, true});
    vrBoundActions.push_back({"squeeze", squeezeAction, true});
    vrBoundActions.push_back({"a", aButton, false});
    vrBoundActions.push_back({"b", bButton, false});
    vrBoundActions.push_back({"menu", menuButton, false});

    xr::Path posePaths[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/aim/pose", posePaths[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/aim/pose", posePaths[1].put());

    xr::Path triggerValuePath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/trigger/value", triggerValuePath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/trigger/value", triggerValuePath[1].put());

    xr::Path thumbstickXPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/thumbstick/x", thumbstickXPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/thumbstick/x", thumbstickXPath[1].put());

    xr::Path thumbstickYPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/thumbstick/y", thumbstickYPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/thumbstick/y", thumbstickYPath[1].put());

    xr::Path trackpadXPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/trackpad/x", trackpadXPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/trackpad/x", trackpadXPath[1].put());

    xr::Path trackpadYPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/trackpad/y", trackpadYPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/trackpad/y", trackpadYPath[1].put());

    xr::Path squeezeValuePath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/squeeze/value", squeezeValuePath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/squeeze/value", squeezeValuePath[1].put());

    xr::Path aClickPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/a/click", aClickPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/a/click", aClickPath[1].put());
    xr::Path bClickPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/b/click", bClickPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/b/click", bClickPath[1].put());
    xr::Path menuClickPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/menu/click", menuClickPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/menu/click", menuClickPath[1].put());
    xr::Path systemClickPath[hands];
    dispatch.xrStringToPath(instance, "/user/hand/left/input/system/click", systemClickPath[0].put());
    dispatch.xrStringToPath(instance, "/user/hand/right/input/system/click", systemClickPath[1].put());


    xr::Path interactionProfilePath;
    xr::InteractionProfileSuggestedBinding suggestedBindings { };
    suggestedBindings.type = xr::StructureType::InteractionProfileSuggestedBinding; //XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
    suggestedBindings.next = nullptr;
    //dispatch.xrStringToPath(instance, "/interaction_profiles/khr/simple_controller", interactionProfilePath.put());

    // suggest a profile's bindings; if the runtime rejects the whole set (some
    // paths of the profile unsupported, e.g. monado's simulated profiles), fall
    // back to attaching bindings one by one and keep only the supported ones
    auto suggestProfileBindings = [&](xr::Path profile, const xr::ActionSuggestedBinding* bindings, uint32_t count) {
        suggestedBindings.interactionProfile = profile;
        suggestedBindings.suggestedBindings = bindings;
        suggestedBindings.countSuggestedBindings = count;
        try {
            instance.suggestInteractionProfileBindings(suggestedBindings);
            return;
        } catch (const std::exception&) {
        }
        for (uint32_t i = 0; i < count; i++) {
            suggestedBindings.suggestedBindings = &bindings[i];
            suggestedBindings.countSuggestedBindings = 1;
            try {
                instance.suggestInteractionProfileBindings(suggestedBindings);
            } catch (const std::exception&) {
                // binding path not supported by this runtime for this profile
            }
        }
    };

    {
        dispatch.xrStringToPath(instance, "/interaction_profiles/valve/index_controller", interactionProfilePath.put());

        const xr::ActionSuggestedBinding bindings[] {
            {poseAction,
                        posePaths[0]},
            {poseAction,
                        posePaths[1]},
            {xLeverAction,
                        thumbstickXPath[0]},
            {xLeverAction,
                        thumbstickXPath[1]},
            {yLeverAction,
                        thumbstickYPath[0]},
            {yLeverAction,
                        thumbstickYPath[1]},
            {grabAction,
                        triggerValuePath[0]},
            {grabAction,
                        triggerValuePath[1]},
            {squeezeAction,
                        squeezeValuePath[0]},
            {squeezeAction,
                        squeezeValuePath[1]},
            {aButton,
                        aClickPath[0]},
            {aButton,
                        aClickPath[1]},
            {bButton,
                        bClickPath[0]},
            {bButton,
                        bClickPath[1]},
            {menuButton,
                        systemClickPath[0]},
            {menuButton,
                        systemClickPath[1]}
        };
        suggestProfileBindings(interactionProfilePath, bindings, sizeof(bindings) / sizeof(bindings[0]));
    }

    {
        dispatch.xrStringToPath(instance, "/interaction_profiles/oculus/touch_controller", interactionProfilePath.put());
        const xr::ActionSuggestedBinding bindings[] {
            {poseAction,
                        posePaths[0]},
            {poseAction,
                        posePaths[1]},
            {xLeverAction,
                        thumbstickXPath[0]},
            {xLeverAction,
                        thumbstickXPath[1]},
            {yLeverAction,
                        thumbstickYPath[0]},
            {yLeverAction,
                        thumbstickYPath[1]},
            {grabAction,
                        triggerValuePath[0]},
            {grabAction,
                        triggerValuePath[1]},
            // Touch: A/B only on the right controller, menu only on the left one
            {aButton,
                        aClickPath[1]},
            {bButton,
                        bClickPath[1]},
            {menuButton,
                        menuClickPath[0]},
            {squeezeAction,
                        squeezeValuePath[0]},
            {squeezeAction,
                        squeezeValuePath[1]}
        };
        suggestProfileBindings(interactionProfilePath, bindings, sizeof(bindings) / sizeof(bindings[0]));
    }

    {
        dispatch.xrStringToPath(instance, "/interaction_profiles/htc/vive_controller", interactionProfilePath.put());

        const xr::ActionSuggestedBinding bindings[] {
            {poseAction,
                        posePaths[0]},
            {poseAction,
                        posePaths[1]},
            {xLeverAction,
                        trackpadXPath[0]},
            {xLeverAction,
                        trackpadXPath[1]},
            {yLeverAction,
                        trackpadYPath[0]},
            {yLeverAction,
                        trackpadYPath[1]},
            {grabAction,
                        triggerValuePath[0]},
            {grabAction,
                        triggerValuePath[1]},
            {squeezeAction,
                        squeezeValuePath[0]},
            {squeezeAction,
                        squeezeValuePath[1]},
            {menuButton,
                        menuClickPath[0]},
            {menuButton,
                        menuClickPath[1]}
        };
        suggestProfileBindings(interactionProfilePath, bindings, sizeof(bindings) / sizeof(bindings[0]));
    }

    {
        dispatch.xrStringToPath(instance, "/interaction_profiles/microsoft/motion_controller", interactionProfilePath.put());

        const xr::ActionSuggestedBinding bindings[] {
            {poseAction,
                        posePaths[0]},
            {poseAction,
                        posePaths[1]},
            {xLeverAction,
                        thumbstickXPath[0]},
            {xLeverAction,
                        thumbstickXPath[1]},
            {yLeverAction,
                        thumbstickYPath[0]},
            {yLeverAction,
                        thumbstickYPath[1]},
            {grabAction,
                        triggerValuePath[0]},
            {grabAction,
                        triggerValuePath[1]},
            {squeezeAction,
                        squeezeValuePath[0]},
            {squeezeAction,
                        squeezeValuePath[1]},
            {menuButton,
                        menuClickPath[0]}
        };
        suggestProfileBindings(interactionProfilePath, bindings, sizeof(bindings) / sizeof(bindings[0]));
    }

    xr::ActionSpaceCreateInfo actionSpaceInfo {};
    actionSpaceInfo.type = xr::StructureType::ActionSpaceCreateInfo;
    actionSpaceInfo.next = nullptr;
    actionSpaceInfo.action = poseAction;
    actionSpaceInfo.poseInActionSpace.orientation.w = 1.f;
    actionSpaceInfo.subactionPath = handPaths[0];

    session.createActionSpace(actionSpaceInfo, handSpaces[0]);
    actionSpaceInfo.subactionPath = handPaths[1];
    session.createActionSpace(actionSpaceInfo, handSpaces[1]);

    xr::SessionActionSetsAttachInfo attachInfo {};
    attachInfo.type = xr::StructureType::SessionActionSetsAttachInfo;
    attachInfo.next = nullptr;
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &actionSet;

    session.attachSessionActionSets(attachInfo);

}


void CoinXRWidget::prepareScene()
{
    m_sceneManager = new SoSceneManager();
    // needed for semi-transparent materials (working plane preview)
    m_sceneManager->getGLRenderAction()->setTransparencyType(SoGLRenderAction::BLEND);
    vpReg = SbViewportRegion(static_cast<short>(m_nRenderWidth), static_cast<short>(m_nRenderHeight));
    m_sceneManager->setViewportRegion(vpReg);
    // AR passthrough: black background -- additive blend treats black as
    // transparent and alpha blend ignores the RGB of alpha-0 pixels (Coin
    // clears with alpha 0), so the real world shows through in both modes
    m_sceneManager->setBackgroundColor(arSessionActive ? SbColor(.0f, .0f, .0f)
                                                       : SbColor(.0f, .0f, .8f));

    hmdrot = SbRotation(0.0f, 0.0f, 0.0f, 0.0f);
    hmdpos = SbVec3f(0.0f, 0.0f, 0.0f);

    // light handling
    SoDirectionalLight *light = new SoDirectionalLight();
    light->direction.setValue(1,-1,-1);
    SoDirectionalLight *light2 = new SoDirectionalLight();
    light2->direction.setValue(-1,-1,-1);
    light2->intensity.setValue(0.6f);
    light2->color.setValue(0.8f,0.8f,1.0f);
    // light intensities from the VR preferences tab
    const float dirI = vrPrefs()->GetInt("DirectionalLightIntesity", 80) / 100.0f;
    light->intensity.setValue(dirI);
    light2->intensity.setValue(0.6f * dirI);
    mirrorEnabled = vrPrefs()->GetBool("MirrorEnable", true);

    for (uint32_t id = 0; id < hands; id++) { //drawing controllers gizmos
        conTrans[id] = new SoTranslation();
        conRotat[id] = new SoRotation();
        conTrans[id]->translation.setValue(0, 0, 0);
        conRotat[id]->rotation.setValue(0, 0, 0, 0);
        conGizmo[id] = new SoCube();
        conGizmo[id]->width.setValue(0.1f);
        conGizmo[id]->height.setValue(0.05f);
        conGizmo[id]->depth.setValue(0.3f);
        gizmoSwitch[id] = new SoSwitch();
        gizmoSwitch[id]->whichChild = SO_SWITCH_ALL;
        gizmoSwitch[id]->addChild(conGizmo[id]);
    }

    scene = new SoSeparator(0); // Placeholder.

    wSep = new SoSeparator;
    worldSep = new SoSeparator;
    worldTransform = new SoMatrixTransform(); //use for navigation in the world
    worldSep->addChild(worldTransform); // world transform lives in the scene graph: the
    // camera and the controller gizmos then use the raw per-eye / per-hand OpenXR
    // poses and stay stereo-consistent by construction (scene space == stage space)
    worldSep->addChild(scene); // the document scene is INSIDE the world transform
    wSep->addChild(worldSep);
    vrPickSep = new SoSeparator;  // pickable VR helpers (line preview, working plane)
    wSep->addChild(vrPickSep);

    conMenuSep = new SoSeparator;

    for_each_side_index([&](uint32_t eyeIndex) {
        rootScene[eyeIndex] = new SoSeparator;
        cGrp[eyeIndex] = new SoGroup();
        sGrp[eyeIndex] = new SoGroup();
        rootScene[eyeIndex]->ref();

        camera[eyeIndex] = new SoFrustumCamera();
        camera[eyeIndex]->nearDistance.setValue(nearPlane);
        camera[eyeIndex]->farDistance.setValue(farPlane);
        camera[eyeIndex]->focalDistance.setValue(5.0f);
        camera[eyeIndex]->viewportMapping.setValue(SoCamera::LEAVE_ALONE);

        rootScene[eyeIndex]->addChild(cGrp[eyeIndex]);
        cGrp[eyeIndex]->addChild(camera[eyeIndex]);

        rootScene[eyeIndex]->addChild(sGrp[eyeIndex]);
        sGrp[eyeIndex]->addChild(light);
        sGrp[eyeIndex]->addChild(light2);

        //controllers
        con0Sep[eyeIndex] = new SoSeparator();
        con1Sep[eyeIndex] = new SoSeparator();
        sGrp[eyeIndex]->addChild(con0Sep[eyeIndex]);
        con0Sep[eyeIndex]->addChild(conTrans[primaryConId]);
        con0Sep[eyeIndex]->addChild(conRotat[primaryConId]);
        con0Sep[eyeIndex]->addChild(gizmoSwitch[primaryConId]);
        sGrp[eyeIndex]->addChild(con1Sep[eyeIndex]);
        con1Sep[eyeIndex]->addChild(conTrans[secondaryConId]);
        con1Sep[eyeIndex]->addChild(conRotat[secondaryConId]);
        con1Sep[eyeIndex]->addChild(gizmoSwitch[secondaryConId]);

        // GUI root (VR menus, picking ray, labels) filled from Python via
        // Gui.VR.guiRoot(); independent from the controller gizmos
        sGrp[eyeIndex]->addChild(conMenuSep);

        //add scene
        sGrp[eyeIndex]->addChild(wSep);

    });
}

void CoinXRWidget::pollXrEvents()
{
    while (true) {
        xr::EventDataBuffer eventBuffer;
        auto pollResult = instance.pollEvent(eventBuffer);
        if (pollResult == xr::Result::EventUnavailable) {
            break;
        }

        switch (eventBuffer.type) {
        case xr::StructureType::EventDataSessionStateChanged:
            onSessionStateChanged(reinterpret_cast<xr::EventDataSessionStateChanged&>(eventBuffer));
            break;

        default:
            break;
        }
    }
}

void CoinXRWidget::onSessionStateChanged(const xr::EventDataSessionStateChanged& sessionStateChangedEvent)
{
    sessionState = sessionStateChangedEvent.state;
    switch (sessionState) {
    case xr::SessionState::Ready:
        if (!quit) {
            session.beginSession(xr::SessionBeginInfo{ xr::ViewConfigurationType::PrimaryStereo });
        }
        break;

    case xr::SessionState::Stopping:
        session.endSession();
        quit = true;
        break;

    default:
        break;
    }
}

bool CoinXRWidget::startXrFrame()
{
    switch (sessionState) {
    case xr::SessionState::Ready: //this is not necessary for Monado, but SteamVR would stuck at Ready state if xrBeginFrame wasn't called
    case xr::SessionState::Focused:
    case xr::SessionState::Synchronized:
    case xr::SessionState::Visible:
        session.waitFrame(xr::FrameWaitInfo{}, frameState);
        return xr::Result::Success == session.beginFrame(xr::FrameBeginInfo{});
    default:
        break;
    }

    return false;
}

bool CoinXRWidget::vrGetSnapshot(VRSnapshot& out)
{
    if (!xrSessionStarted || quit) {
        return false;
    }
    std::lock_guard<std::mutex> lock(vrMutex);
    out = vrSnapshot;
    return true;
}

std::vector<std::pair<std::string, int>> CoinXRWidget::vrPollEvents()
{
    std::lock_guard<std::mutex> lock(vrMutex);
    std::vector<std::pair<std::string, int>> events = std::move(vrEvents);
    vrEvents.clear();
    return events;
}

void CoinXRWidget::vrQueueEvents(const std::vector<std::pair<std::string, int>>& events)
{
    std::lock_guard<std::mutex> lock(vrMutex);
    vrEvents.insert(vrEvents.end(), events.begin(), events.end());
}

void CoinXRWidget::vrSetWorldTransform(const SbVec3f& translation, const SbRotation& rotation)
{
    std::lock_guard<std::mutex> lock(vrMutex);
    // The node lives in the scene graph, so its MATRIX must be T(t)*R(r), i.e.
    // p -> R*p + t (same convention as App.Placement). NB: SbMatrix T.multRight(R)
    // would give R*T, so use setTransform() which builds T*R.
    SbMatrix m;
    m.setTransform(translation, rotation, SbVec3f(1.0f, 1.0f, 1.0f));
    worldTransform->matrix.setValue(m); // SoMatrixTransform: matrix field used verbatim
    lastWorldPos = translation;
    lastWorldRot = rotation;
}

void CoinXRWidget::vrGetWorldTransform(SbVec3f& translation, SbRotation& rotation)
{
    std::lock_guard<std::mutex> lock(vrMutex);
    translation = lastWorldPos;
    rotation = lastWorldRot;
}

void CoinXRWidget::vrFillHeadSnapshot()
{
    std::lock_guard<std::mutex> lock(vrMutex);
    vrSnapshot.headPosition = hmdpos;
    vrSnapshot.headOrientation = hmdrot;
    for_each_side_index([&](uint32_t eyeIndex) {
        const auto& viewState = eyeViewStates[eyeIndex];
        if (eyeIndex == 0) {
            vrSnapshot.fovLeft = viewState.fov.angleLeft;
            vrSnapshot.fovRight = viewState.fov.angleRight;
            vrSnapshot.fovTop = viewState.fov.angleUp;
            vrSnapshot.fovBottom = viewState.fov.angleDown;
        }
    });
}

void CoinXRWidget::vrFillControllerSnapshot(uint32_t i, const SbVec3f& pos, const SbRotation& rot,
                                            bool poseActive)
{
    std::lock_guard<std::mutex> lock(vrMutex);
    VRControllerSnapshot& c = vrSnapshot.controllers[i];
    c.position = pos;
    c.orientation = rot;
    c.poseActive = poseActive;
}

void CoinXRWidget::vrFillActionMaps(uint32_t i,
                                    const std::map<std::string, float>& analog,
                                    const std::map<std::string, bool>& digital)
{
    std::vector<std::pair<std::string, int>> newEvents;
    {
        std::lock_guard<std::mutex> lock(vrMutex);
        VRControllerSnapshot& c = vrSnapshot.controllers[i];
        // edge events for boolean actions (a_pressed, menu_released, ...)
        for (const auto& kv : digital) {
            auto it = c.digitalActions.find(kv.first);
            const bool prev = (it != c.digitalActions.end()) && it->second;
            if (!prev && kv.second) {
                newEvents.emplace_back(kv.first + "_pressed", static_cast<int>(i));
            } else if (prev && !kv.second) {
                newEvents.emplace_back(kv.first + "_released", static_cast<int>(i));
            }
        }
        // edge events for the analog trigger (threshold 0.5)
        auto trigIt = analog.find("trigger");
        if (trigIt != analog.end()) {
            auto prevIt = c.analogActions.find("trigger");
            const float prev = (prevIt != c.analogActions.end()) ? prevIt->second : 0.0f;
            if (prev < 0.5f && trigIt->second >= 0.5f) {
                newEvents.emplace_back("trigger_pressed", static_cast<int>(i));
            } else if (prev >= 0.5f && trigIt->second < 0.5f) {
                newEvents.emplace_back("trigger_released", static_cast<int>(i));
            }
        }
        c.analogActions = analog;
        c.digitalActions = digital;
    }
    // Broadcast to registered Python handlers (Gui.VR.addEventHandler) first; a handler may
    // steal an event by returning True. Only unconsumed events go to the pollEvents() queue,
    // so user scripts and the internal Mod/VR logic do not compete for the same events.
    std::vector<std::pair<std::string, int>> queued = newEvents;
    if (!newEvents.empty()) {
        Base::PyGILStateLocker gil;
        queued = Gui::VRSessionPy::dispatchEvents(newEvents);
    }
    if (!queued.empty()) {
        std::lock_guard<std::mutex> lock(vrMutex);
        vrEvents.insert(vrEvents.end(), queued.begin(), queued.end());
    }
}


void CoinXRWidget::updateXrViews()
{
    xr::ViewState vs;
    xr::ViewLocateInfo vi{ xr::ViewConfigurationType::PrimaryStereo, frameState.predictedDisplayTime, space };
    eyeViewStates = session.locateViewsToVector(vi, &(vs.operator XrViewState&()));
    for_each_side_index([&](size_t eyeIndex) {
        const auto& viewState = eyeViewStates[eyeIndex];

        hmdrot = SbRotation(viewState.pose.orientation.x, viewState.pose.orientation.y, viewState.pose.orientation.z, viewState.pose.orientation.w);
        hmdpos = SbVec3f(viewState.pose.position.x, viewState.pose.position.y, viewState.pose.position.z); //get global position and orientation for both cameras

        //Base::Console().warning("Hmd location: %f %f %f\n",
         //                       hmdpos[0], hmdpos[1], hmdpos[2]);

        // Camera pose = raw per-eye OpenXR pose. The world transform lives in the
        // scene graph (wSep), so no composition is needed here and both eyes stay
        // stereo-consistent by construction.
        camera[eyeIndex]->orientation.setValue(hmdrot);
        camera[eyeIndex]->position.setValue(hmdpos);

        float pfLeft = tan(viewState.fov.angleLeft);
        float pfRight = tan(viewState.fov.angleRight);
        float pfTop = tan(viewState.fov.angleUp);
        float pfBottom = tan(viewState.fov.angleDown);
        camera[eyeIndex]->aspectRatio.setValue((pfTop - pfBottom)/(pfRight - pfLeft));
        camera[eyeIndex]->nearDistance.setValue(nearPlane);
        camera[eyeIndex]->farDistance.setValue(farPlane);
        camera[eyeIndex]->left.setValue(nearPlane * pfLeft);
        camera[eyeIndex]->right.setValue(nearPlane * pfRight);
        camera[eyeIndex]->top.setValue(nearPlane * pfTop);
        camera[eyeIndex]->bottom.setValue(nearPlane * pfBottom);

    });
    vrFillHeadSnapshot();
}

void CoinXRWidget::updateXrControls()
{
    const xr::ActiveActionSet activeActionSet(actionSet, xr::Path());

    xr::ActionsSyncInfo syncInfo {};
    syncInfo.type = xr::StructureType::ActionsSyncInfo;
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeActionSet;

    session.syncActions(syncInfo);

    xr::SpaceLocation spaceLocation[hands]; //xrSpaceLocation contains "pose" field with position and orientation

    SbRotation conrot[2];
    SbVec3f conpos[2];
    for (uint32_t i = 0; i < hands; i++)
    {
        xr::ActionStatePose poseState {};
        poseState.type = xr::StructureType::ActionStatePose;
        poseState.next = nullptr;

        xr::ActionStateGetInfo getInfo {};
        getInfo.type = xr::StructureType::ActionStateGetInfo;
        getInfo.next = nullptr;
        getInfo.action = poseAction;
        getInfo.subactionPath = handPaths[i];

        session.getActionStatePose(getInfo, poseState);

        spaceLocation[i].type = xr::StructureType::SpaceLocation;
        spaceLocation[i].next = nullptr;

        handSpaces[i].locateSpace(space, frameState.predictedDisplayTime, spaceLocation[i]);
        /*Base::Console().warning("Hand pose %d: %f %f %f %f, %f %f %f\n", i,
                                spaceLocation[i].pose.orientation.x, spaceLocation[i].pose.orientation.y,
                                spaceLocation[i].pose.orientation.z, spaceLocation[i].pose.orientation.w,
                                spaceLocation[i].pose.position.x, spaceLocation[i].pose.position.y,
                                spaceLocation[i].pose.position.z);*/

        conrot[i] = SbRotation(spaceLocation[i].pose.orientation.x, spaceLocation[i].pose.orientation.y,
                               spaceLocation[i].pose.orientation.z, spaceLocation[i].pose.orientation.w);
        conpos[i] = SbVec3f(spaceLocation[i].pose.position.x, spaceLocation[i].pose.position.y,
                            spaceLocation[i].pose.position.z);



        // Gizmo pose = raw controller pose in stage space. The scene graph (incl. the
        // world transform) is in stage space too, and each eye's camera uses its raw
        // eye pose, so the gizmo appears exactly at the physical hand in both eyes.
        conTrans[i]->translation.setValue(conpos[i]);
        conRotat[i]->rotation.setValue(conrot[i]);


        vrFillControllerSnapshot(i, conpos[i], conrot[i], poseState.isActive != 0);

        // generic name-keyed action map for the Python API (Gui.VR.controllerState()["actions"])
        {
            std::map<std::string, float> analog;
            std::map<std::string, bool> digital;
            for (const VRBoundAction& ba : vrBoundActions) {
                xr::ActionStateGetInfo gi{};
                gi.type = xr::StructureType::ActionStateGetInfo;
                gi.action = ba.action;
                gi.subactionPath = handPaths[i];
                if (ba.isFloat) {
                    xr::ActionStateFloat st{};
                    st.type = xr::StructureType::ActionStateFloat;
                    session.getActionStateFloat(gi, st);
                    analog[ba.name] = st.currentState;
                } else {
                    xr::ActionStateBoolean st{};
                    st.type = xr::StructureType::ActionStateBoolean;
                    session.getActionStateBoolean(gi, st);
                    digital[ba.name] = st.currentState != 0;
                }
            }
            vrFillActionMaps(i, analog, digital);
        }
    }
}

void CoinXRWidget::vrSetGizmoVisible(bool visible)
{
    for (uint32_t i = 0; i < hands; i++) {
        gizmoSwitch[i]->whichChild = visible ? SO_SWITCH_ALL : SO_SWITCH_NONE;
    }
}

void CoinXRWidget::vrSetModelScale(float sf)
{
    if (sf <= 0.f) {
        return;
    }
    if (modelScaleNode) {
        modelScaleNode->scaleFactor.setValue(sf, sf, sf);
    }
    // The async worker applies the scale as a draw-time correction uniform
    // (current/baked on uWorld), so a slider move is instant even on huge
    // models -- no re-extraction freeze. The node still carries the scale for
    // the Coin path, the live edit-mode drawing and the Python conversions.
    // Only when an extraction is in flight (its chunks may bake a mix of
    // old/new scales) queue one re-extraction to restore consistency.
    if (asyncRenderer) {
        asyncRenderer->setCurrentModelScale(sf);
        if (asyncRenderer->extracting())
            asyncRenderer->sceneContentChanged();
    }
}

float CoinXRWidget::vrModelScale() const
{
    if (modelScaleNode) {
        return modelScaleNode->scaleFactor.getValue()[0];
    }
    return 0.001f;
}

// resolve the document object whose view-provider root node appears in the picked
// path -- the same object SoRayPickAction-based code reports via the picked path
static std::string objectLabelForPath(SoPath* path)
{
    if (!path) {
        return {};
    }
    App::Document* doc = App::GetApplication().getActiveDocument();
    if (!doc) {
        return {};
    }
    for (App::DocumentObject* obj : doc->getObjects()) {
        Gui::ViewProvider* vp = Gui::Application::Instance->getViewProvider(obj);
        if (!vp) {
            continue;
        }
        const SoSeparator* root = vp->getRoot();
        for (int i = 0; i < path->getLength(); i++) {
            if (path->getNode(i) == root) {
                const std::string label = obj->Label.getValue();
                return !label.empty() ? label : obj->getNameInDocument();
            }
        }
    }
    return {};
}

// node names along a picked path, same style as VRAsyncRenderer::pathInfoForId
static std::string pathNodeNames(const SoPath* p)
{
    std::string info;
    if (!p) {
        return info;
    }
    for (int i = 0; i < p->getLength(); i++) {
        const SbName name = p->getNode(i)->getName();
        if (name.getLength() > 0) {
            if (!info.empty()) {
                info += " / ";
            }
            info += name.getString();
        }
    }
    return info;
}
bool CoinXRWidget::vrGpuPick(uint32_t& id, SbVec3f& point, SbVec3f& normal, std::string& label,
                             long long* part, bool* isLine)
{
    if (!asyncRenderer) {
        return false;
    }
    float p[3], n[3];
    if (!asyncRenderer->getLastPick(&id, p, n)) {
        return false;
    }
    point = SbVec3f(p[0], p[1], p[2]);
    normal = SbVec3f(n[0], n[1], n[2]);
    label = asyncRenderer->labelForId(id);
    if (part) {
        *part = asyncRenderer->partForId(id, isLine);
    }
    return true;
}

bool CoinXRWidget::vrRayPick(const SbVec3f& origin, const SbVec3f& direction, SbVec3f& hitPoint,
                             SbVec3f& hitNormal, std::string* label,
                             long long* part, bool* isLine)
{
    // Pure scene query used by the Python-side interaction logic (Mod/VR), e.g. teleport
    // picking or working-plane placement. The ray is given in scene (document) space --
    // the same space in which the controller gizmos (conTrans/conRotat) are placed --
    // and the returned hit point/normal are in that space too.
    std::lock_guard<std::mutex> lock(vrMutex);
    SoRayPickAction pickAction(vpReg);
    pickAction.setRay(origin, direction, nearPlane, farPlane);
    // No coarse scene-action mutex (see VRAsyncRenderer.h): selection roots
    // guard their per-action stack map internally, and the extractor thread's
    // SoCallbackAction traversals never touch this action's contextMap/SelStack.
    pickAction.apply(wSep);
    const SoPickedPoint* pickedPoint = pickAction.getPickedPoint();
    if (!pickedPoint) {
        return false;
    }
    hitPoint = pickedPoint->getPoint();
    hitNormal = pickedPoint->getNormal();
    if (label) {
        std::string lbl = objectLabelForPath(pickedPoint->getPath());
        if (lbl.empty()) {
            lbl = pathNodeNames(pickedPoint->getPath());
        }
        *label = lbl;
    }
    if (part) {
        *part = -1;
        if (isLine) {
            *isLine = false;
        }
        const SoDetail* d = pickedPoint->getDetail();
        if (d && d->isOfType(SoFaceDetail::getClassTypeId())) {
            *part = static_cast<const SoFaceDetail*>(d)->getPartIndex();
        }
        else if (d && d->isOfType(SoLineDetail::getClassTypeId())) {
            *part = static_cast<const SoLineDetail*>(d)->getPartIndex();
            if (isLine) {
                *isLine = true;
            }
        }
    }
    return true;
}

void CoinXRWidget::vrBeginEdit(const std::vector<std::string>& names)
{
    if (!asyncRenderer)
        return;  // the standard Coin renderer already draws the live tree
    // replace any previous edit session immediately (old vrEndEdit semantics:
    // drop the live paths and restore the skipped subtrees at once) -- a new
    // edit session must not inherit a pending retire-on-swap
    clearEditPaths();
    if (asyncRenderer) {
        asyncRenderer->setSkipSubtrees({});
        asyncRenderer->sceneContentChanged();
        vrReextractForce = true;
    }
    App::Document* doc = App::GetApplication().getActiveDocument();
    if (!doc)
        return;
    std::vector<SoNode*> roots;
    for (const std::string& name : names) {
        App::DocumentObject* obj = doc->getObject(name.c_str());
        if (!obj)
            continue;
        Gui::ViewProvider* vp = Gui::Application::Instance->getViewProvider(obj);
        if (!vp || !vp->getRoot())
            continue;
        SoNode* root = vp->getRoot();
        // path from the scene root to the view provider root: applying it renders
        // the object with all ancestor transforms (unit scale, placements)
        SoSearchAction sa;
        sa.setNode(root);
        sa.setInterest(SoSearchAction::FIRST);
        // No coarse scene-action mutex (see VRAsyncRenderer.h note).
        sa.apply(scene);
        SoPath* p = sa.getPath();
        if (p) {
            p->ref();
            vrEditPaths.push_back(p);
            roots.push_back(root);
        }
    }
    if (vrEditPaths.empty())
        return;
    // leave the edited objects out of the extracted batch; the next frame
    // re-extracts without them and they are drawn live until vrEndEdit()
    asyncRenderer->setSkipSubtrees(roots);
    asyncRenderer->sceneContentChanged();
    vrReextractForce = true;
}

void CoinXRWidget::clearEditPaths()
{
    for (SoPath* p : vrEditPaths)
        p->unref();
    vrEditPaths.clear();
    vrEditRetireAfterGen = 0;
}

void CoinXRWidget::vrEndEdit()
{
    if (vrEditPaths.empty())
        return;
    if (asyncRenderer) {
        asyncRenderer->setSkipSubtrees({});
        // put the edited objects back into the static batch (final geometry)
        asyncRenderer->sceneContentChanged();
        vrReextractForce = true;
        // Keep drawing the edited objects live until that re-extraction swaps
        // in (retire check in renderXrFrame). Clearing vrEditPaths here would
        // leave a window (measured ~1.7 s on abenics_gears) where the object is
        // drawn by nothing: not yet in the static batch, no longer live.
        // Retire only on a swap of a generation STARTED after this call (when
        // skipSubtrees was already cleared), so an in-flight older generation
        // swapping in first does not retire early.
        vrEditRetireAfterGen = asyncRenderer->currentExtractGeneration();
    }
    else {
        clearEditPaths();
    }
}

std::vector<long> CoinXRWidget::vrTriStats()
{
    // Traverse the world scene with SoCallbackAction and count generated primitives,
    // keyed by the tail node of the current path (the shape's owner in the scene graph).
    std::lock_guard<std::mutex> lock(vrMutex);
    struct Ctx {
        long tris = 0, lines = 0, points = 0;
        std::set<const SoNode*> objects;
    } ctx;
    SoCallbackAction action(vpReg);
    action.addTriangleCallback(SoShape::getClassTypeId(),
        [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex*,
           const SoPrimitiveVertex*, const SoPrimitiveVertex*) {
            auto* c = static_cast<Ctx*>(userdata);
            c->tris++;
            const SoPath* p = a->getCurPath();
            if (p && p->getLength() > 0) {
                c->objects.insert(p->getTail());
            }
        },
        &ctx);
    action.addLineSegmentCallback(SoShape::getClassTypeId(),
        [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex*,
           const SoPrimitiveVertex*) {
            auto* c = static_cast<Ctx*>(userdata);
            c->lines++;
            const SoPath* p = a->getCurPath();
            if (p && p->getLength() > 0) {
                c->objects.insert(p->getTail());
            }
        },
        &ctx);
    action.addPointCallback(SoShape::getClassTypeId(),
        [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex*) {
            auto* c = static_cast<Ctx*>(userdata);
            c->points++;
            const SoPath* p = a->getCurPath();
            if (p && p->getLength() > 0) {
                c->objects.insert(p->getTail());
            }
        },
        &ctx);
    action.apply(wSep);
    return {ctx.tris, ctx.lines, ctx.points, static_cast<long>(ctx.objects.size())};
}

void CoinXRWidget::endXrFrame()
{
    xr::FrameEndInfo frameEndInfo(frameState.predictedDisplayTime, xrBlendMode, 0, nullptr);
    if (frameState.shouldRender) {
        for_each_side_index([&](uint32_t eyeIndex) {
            auto& layerView = projectionLayerViews[eyeIndex];
            const auto& eyeView = eyeViewStates[eyeIndex];
            layerView.fov = eyeView.fov;
            layerView.pose = eyeView.pose;

        });
        frameEndInfo.layerCount = static_cast<uint32_t>(layersPointers.size());
        frameEndInfo.layers = layersPointers.data();
    }
    session.endFrame(frameEndInfo);
}

void CoinXRWidget::quitRendering()
{
    quit = true;
    Base::Console().warning("XR rendering stopped \n");
}

#endif //BUILD_OPENXR
