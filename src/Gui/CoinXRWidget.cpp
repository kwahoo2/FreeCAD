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

#include "Base/Exception.h"
#include <Base/Console.h>
#include <Base/Interpreter.h>
#include <QGuiApplication>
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

#if BUILD_OPENXR

#undef max

CoinXRWidget::CoinXRWidget() : QOpenGLWidget()
{
     mXRi = new XRInteraction();
     mXRi->setPriAndSecController(primaryConId, secondaryConId);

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
    if (xrTimer) {
        xrTimer->stop();
    }
    // GL objects were created in the offscreen XR context; destroy them there.
    makeXrCurrent();

    for_each_side_index([&](uint32_t eyeIndex) {
        rootScene[eyeIndex]->unref();
    });

    if (fboMsaa != 0) {
        glDeleteFramebuffers(1, &fboMsaa);
        fboMsaa = 0;
    }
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
    delete  mXRi;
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
    wSep->replaceChild(scene, sceneGraph);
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
            glDisable(GL_CULL_FACE);
            glDisable(GL_DEPTH_TEST);
            glClearDepth(1.0);
            glDisable(GL_SCISSOR_TEST);

            // Force alpha to 1 (alpha-only clear, RGB untouched): Coin clears the scene with
            // alpha 0 (SoSceneManager::setBackgroundColor uses SbColor4f(color, 0)) and the
            // resolve below copies alpha into the swapchain image / mirror texture.
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
            glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

            // resolve the MSAA framebuffer into the swapchain image
            glBindFramebuffer(GL_FRAMEBUFFER, fbo.id);
            glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, swapchainImages[swapchainIndex].image, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fboMsaa);
            glBlitFramebuffer(
                        0, 0, static_cast<int>(m_nRenderWidth), static_cast<int>(m_nRenderHeight),
                        0, 0, static_cast<int>(m_nRenderWidth), static_cast<int>(m_nRenderHeight),
                        GL_COLOR_BUFFER_BIT, GL_NEAREST);

            // copy the resolved image into the mirror texture for the preview widget
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo.id);
            glBindTexture(GL_TEXTURE_2D, mirrorTexture);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                static_cast<GLsizei>(m_nRenderWidth), static_cast<GLsizei>(m_nRenderHeight));
            glBindTexture(GL_TEXTURE_2D, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            Q_ASSERT(!glGetError());
            swapchain.releaseSwapchainImage(xr::SwapchainImageReleaseInfo{});

        }
        qint64 et = eTimer.nsecsElapsed();
        eTimer.restart();

        movSpeed = static_cast<float>(et) * 0.000000005f;
        if (et > 0)
        {
            qint64 frt = 1000000000 / et;
            this->setWindowTitle(QString::fromStdString("FreeCAD OpenXR - Framerate: ") + QString::number(frt) + QString::fromStdString(" FPS"));
        }
        endXrFrame();
        update(); //schedule preview repaint (paintGL draws mirrorTexture)
        updateXrGui();
    }
    doneXrCurrent();
}

void CoinXRWidget::paintGL()
{
    // The XR image is rendered offscreen by renderXrFrame(); here we only draw the mirror
    // texture as a fullscreen quad. Legacy GL is fine: the widget uses a compatibility context.
    glViewport(0, 0, width(), height());
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (mirrorTexture != 0) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, mirrorTexture);
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(-1.0f, -1.0f);
        glTexCoord2f(1.0f, 0.0f); glVertex2f(1.0f, -1.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex2f(1.0f, 1.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(-1.0f, 1.0f);
        glEnd();
        glBindTexture(GL_TEXTURE_2D, 0);
        glDisable(GL_TEXTURE_2D);
    }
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
void CoinXRWidget::prepareXrSession()
{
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
        swapchainCreateInfo.usageFlags = xr::SwapchainUsageFlagBits::TransferDst;
        swapchainCreateInfo.format = static_cast<int64_t>(GL_SRGB8_ALPHA8);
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

    for (uint32_t i = 0; i < hands; i++)
    {
        currTriggerVal[i] = 0.0f;
        oldTriggerVal[i] = 0.0f;
    }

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
        suggestedBindings.suggestedBindings = bindings;
        suggestedBindings.interactionProfile = interactionProfilePath;
        suggestedBindings.countSuggestedBindings = sizeof(bindings) / sizeof(bindings[0]);
        try {
            instance.suggestInteractionProfileBindings(suggestedBindings);
        } catch (const std::exception& e) {
            // a runtime may not support every path of a profile (e.g. monado simulated);
            // skip that profile instead of failing the whole session
            Base::Console().warning("CoinXRWidget: skipping interaction profile bindings: {}\n", e.what());
        }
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
        suggestedBindings.suggestedBindings = bindings;
        suggestedBindings.interactionProfile = interactionProfilePath;
        suggestedBindings.countSuggestedBindings = sizeof(bindings) / sizeof(bindings[0]);
        try {
            instance.suggestInteractionProfileBindings(suggestedBindings);
        } catch (const std::exception& e) {
            // a runtime may not support every path of a profile (e.g. monado simulated);
            // skip that profile instead of failing the whole session
            Base::Console().warning("CoinXRWidget: skipping interaction profile bindings: {}\n", e.what());
        }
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
        suggestedBindings.suggestedBindings = bindings;
        suggestedBindings.interactionProfile = interactionProfilePath;
        suggestedBindings.countSuggestedBindings = sizeof(bindings) / sizeof(bindings[0]);
        try {
            instance.suggestInteractionProfileBindings(suggestedBindings);
        } catch (const std::exception& e) {
            // a runtime may not support every path of a profile (e.g. monado simulated);
            // skip that profile instead of failing the whole session
            Base::Console().warning("CoinXRWidget: skipping interaction profile bindings: {}\n", e.what());
        }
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
        suggestedBindings.suggestedBindings = bindings;
        suggestedBindings.interactionProfile = interactionProfilePath;
        suggestedBindings.countSuggestedBindings = sizeof(bindings) / sizeof(bindings[0]);
        try {
            instance.suggestInteractionProfileBindings(suggestedBindings);
        } catch (const std::exception& e) {
            // a runtime may not support every path of a profile (e.g. monado simulated);
            // skip that profile instead of failing the whole session
            Base::Console().warning("CoinXRWidget: skipping interaction profile bindings: {}\n", e.what());
        }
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
    vpReg = SbViewportRegion(static_cast<short>(m_nRenderWidth), static_cast<short>(m_nRenderHeight));
    m_sceneManager->setViewportRegion(vpReg);
    m_sceneManager->setBackgroundColor(SbColor(.0f, .0f, .8f));

    hmdrot = SbRotation(0.0f, 0.0f, 0.0f, 0.0f);
    hmdpos = SbVec3f(0.0f, 0.0f, 0.0f);

    // light handling
    SoDirectionalLight *light = new SoDirectionalLight();
    light->direction.setValue(1,-1,-1);
    SoDirectionalLight *light2 = new SoDirectionalLight();
    light2->direction.setValue(-1,-1,-1);
    light2->intensity.setValue(0.6f);
    light2->color.setValue(0.8f,0.8f,1.0f);

    for (uint32_t id = 0; id < hands; id++) { //drawing controllers gizmos
        conTrans[id] = new SoTranslation();
        conRotat[id] = new SoRotation();
        conTrans[id]->translation.setValue(0, 0, 0);
        conRotat[id]->rotation.setValue(0, 0, 0, 0);
        conGizmo[id] = new SoCube();
        conGizmo[id]->width.setValue(0.1f);
        conGizmo[id]->height.setValue(0.05f);
        conGizmo[id]->depth.setValue(0.3f);
        conStick[id] = new SoCylinder();
        stickRotat[id] = new SoRotation();
        stickRotat[id]->rotation.setValue(0, 0, 0, 0);
        conStick[id]->radius.setValue(0.03f);
        conStick[id]->height.setValue(0.1f);
    }

    scene = new SoSeparator(0); // Placeholder.

    wSep = new SoSeparator;
    worldTransform = new SoTransform(); //use for navigation in the world
    transfMod = new SoTransform(); //modifier of transformation

    //wSep->addChild(worldTransform);
    wSep->addChild(scene);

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
        con0Sep[eyeIndex]->addChild(conGizmo[primaryConId]);
        con0Sep[eyeIndex]->addChild(conMenuSep); //menu follows controller placement
        con0Sep[eyeIndex]->addChild(stickRotat[primaryConId]);
        con0Sep[eyeIndex]->addChild(conStick[primaryConId]);
        sGrp[eyeIndex]->addChild(con1Sep[eyeIndex]);
        con1Sep[eyeIndex]->addChild(conTrans[secondaryConId]);
        con1Sep[eyeIndex]->addChild(conRotat[secondaryConId]);
        con1Sep[eyeIndex]->addChild(conGizmo[secondaryConId]);
        con1Sep[eyeIndex]->addChild(stickRotat[secondaryConId]);
        con1Sep[eyeIndex]->addChild(conStick[secondaryConId]);

        //add ray for picking objects for each eye
        sGrp[eyeIndex]->addChild(mXRi->getRaySeparator());

        //add scene
        sGrp[eyeIndex]->addChild(wSep);

    });
    conMenuSep->addChild(mXRi->getMenuSeparator());//Menu container modified in XRInteraction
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
    worldTransform->translation.setValue(translation);
    worldTransform->rotation.setValue(rotation);
}

void CoinXRWidget::vrGetWorldTransform(SbVec3f& translation, SbRotation& rotation)
{
    std::lock_guard<std::mutex> lock(vrMutex);
    translation = worldTransform->translation.getValue();
    rotation = worldTransform->rotation.getValue();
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
    vrNoteStolenEdges(newEvents, queued);
    if (!queued.empty()) {
        std::lock_guard<std::mutex> lock(vrMutex);
        vrEvents.insert(vrEvents.end(), queued.begin(), queued.end());
    }
}

void CoinXRWidget::vrNoteStolenEdges(const std::vector<std::pair<std::string, int>>& all,
                                     const std::vector<std::pair<std::string, int>>& unconsumed)
{
    // Called for every batch of input edge events (real hardware via vrFillActionMaps and
    // synthetic via Gui.VR.simulateEvent). If a Python handler stole a trigger edge, the
    // internal C++ trigger logic must not react to it (checked in updateXrGui).
    auto occurred = [&](const char* name, uint32_t h) {
        for (const auto& e : all) {
            if (e.first == name && e.second == static_cast<int>(h)) return true;
        }
        return false;
    };
    auto survived = [&](const char* name, uint32_t h) {
        for (const auto& e : unconsumed) {
            if (e.first == name && e.second == static_cast<int>(h)) return true;
        }
        return false;
    };
    for (uint32_t h = 0; h < hands; ++h) {
        if (occurred("trigger_pressed", h) && !survived("trigger_pressed", h)) {
            vrTriggerPressStolen[h] = true;
        }
        if (occurred("trigger_released", h)) {
            vrTriggerPressStolen[h] = false; // hold over; picking may resume on next press
            if (!survived("trigger_released", h)) {
                vrTriggerReleaseStolen[h] = true;
            }
        }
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

        SoTransform *camTransform = new SoTransform();
        camTransform->translation.setValue(worldTransform->translation.getValue()); //transfer values only
        camTransform->rotation.setValue(worldTransform->rotation.getValue());
        camTransform->center.setValue(worldTransform->center.getValue());

        SoTransform *hmdTransf = new SoTransform();
        hmdTransf->translation.setValue(hmdpos);
        hmdTransf->rotation.setValue(hmdrot);

        camTransform->combineLeft(hmdTransf); //combine real hmd and arificial (stick-driven) camera movement

        camera[eyeIndex]->orientation.setValue(camTransform->rotation.getValue());
        camera[eyeIndex]->position.setValue(camTransform->translation.getValue());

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
    userMovSpeed = mXRi->getMovementSpeed();
    userRotSpeed = mXRi->getRotationSpeed();
    controlScheme = mXRi->getControlScheme();

    const xr::ActiveActionSet activeActionSet(actionSet, xr::Path());

    xr::ActionsSyncInfo syncInfo {};
    syncInfo.type = xr::StructureType::ActionsSyncInfo;
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeActionSet;

    session.syncActions(syncInfo);

    xr::SpaceLocation spaceLocation[hands]; //xrSpaceLocation contains "pose" field with position and orientation
    xr::ActionStateFloat xLeverValue[hands]; //analog stick
    xr::ActionStateFloat yLeverValue[hands];
    xr::ActionStateFloat grabValue[hands];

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



        SoTransform *conTransform = new SoTransform();
        conTransform->translation.setValue(worldTransform->translation.getValue());
        conTransform->rotation.setValue(worldTransform->rotation.getValue());
        conTransform->center.setValue(worldTransform->center.getValue());

        SoTransform *localConTransf = new SoTransform();
        localConTransf->translation.setValue(conpos[i]);
        localConTransf->rotation.setValue(conrot[i]);
        conTransform->combineLeft(localConTransf); //combine real hmd and arificial (stick-driven) movement

        conTrans[i]->translation.setValue(conTransform->translation.getValue());
        conRotat[i]->rotation.setValue(conTransform->rotation.getValue());


        //analog sticks
        getInfo.action = xLeverAction;
        session.getActionStateFloat(getInfo, xLeverValue[i]);

        getInfo.action = yLeverAction;
        session.getActionStateFloat(getInfo, yLeverValue[i]);


        /*Base::Console().warning("Stick %d: Xval %f Yval %f \n", i,
                                xLeverValue[i].currentState, yLeverValue[i].currentState);*/

        //triggers
        getInfo.action = grabAction;
        session.getActionStateFloat(getInfo, grabValue[i]);

        // refresh the Python-readable input snapshot (Gui.VR)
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

        /*Base::Console().warning("Trigger %d: %f \n", i,
                                grabValue[i].currentState);*/

        //scene transformations
        float xaxis = xLeverValue[i].currentState;
        float yaxis = yLeverValue[i].currentState;
        currTriggerVal[i] = grabValue[i].currentState;

        SoRotationXYZ *xrot = new SoRotationXYZ;
        xrot->axis.setValue(SoRotationXYZ::Z); //X of a controller rotates around worls's Z
        xrot->angle.setValue(-xaxis);
        SoRotationXYZ *yrot = new SoRotationXYZ;
        yrot->axis.setValue(SoRotationXYZ::X); //Y of a controller rotates around worls's X
        yrot->angle.setValue(-yaxis);
        xrot->getRotation();
        stickRotat[i]->rotation.setValue(xrot->getRotation() * yrot->getRotation());

        float finalMovSpeed = movSpeed * userMovSpeed;

        if (controlScheme == 0)
        {
            float qx = localConTransf->rotation.getValue()[0];
            float qy = localConTransf->rotation.getValue()[1];
            float qz = localConTransf->rotation.getValue()[2];
            float qw = localConTransf->rotation.getValue()[3];

            //https://www.euclideanspace.com/maths/geometry/rotations/conversions/quaternionToMatrix/index.htm
            float mat00 = 1-2*qy*qy-2*qz*qz;
            //float mat01 = 2*qx*qy-2*qz*qw;
            float mat02 = 2*qx*qz+2*qy*qw;
            float mat10 = 2*qx*qy+2*qz*qw;
            //float mat11 = 1-2*qx*qx-2*qz*qz;
            float mat12 = 2*qy*qz-2*qx*qw;
            float mat20 = 2*qx*qz-2*qy*qw;
            //float mat21 = 2*qy*qz+2*qx*qw;
            float mat22 = 1-2*qx*qx-2*qy*qy;

            if (i == primaryConId){
                SbVec3f step = SbVec3f(0.0f, 0.0f, 0.0f);
                float z0 = mat02;
                float z1 = mat12;
                float z2 = mat22;
                step = SbVec3f(-yaxis * z0 * finalMovSpeed, -yaxis * z1 * finalMovSpeed, -yaxis * z2 * finalMovSpeed);
                transfMod->translation.setValue(step);

                if (!mXRi->isMenuMode()) //do not allow user movement if menumode is active
                {
                    worldTransform->combineLeft(transfMod);
                }

            }
            if (i == secondaryConId){
                SbVec3f conXaxis = SbVec3f(mat00, mat10, mat20);
                SbVec3f conZaxis = SbVec3f(mat02, mat12, mat22);
                SbRotation conXrot = SbRotation(conXaxis, -yaxis); //stick moves world around one of controller axes
                SbRotation conZrot = SbRotation(conZaxis, -xaxis);
                SbRotation padrot = SbRotation();
                padrot = conXrot * conZrot;
                padrot.scaleAngle(0.5f * movSpeed * userRotSpeed);
                transfMod->center.setValue(conpos[i]);
                transfMod->rotation.setValue(padrot);
                if (!mXRi->isMenuMode())
                {
                    worldTransform->combineLeft(transfMod);
                }
            }
        }
        if (controlScheme == 1)
        {
            float qx = hmdrot[0];
            float qy = hmdrot[1];
            float qz = hmdrot[2];
            float qw = hmdrot[3];

            float mat02 = 2*qx*qz+2*qy*qw;
            float mat22 = 1-2*qx*qx-2*qy*qy;

            if (i == primaryConId){
                SbVec3f step = SbVec3f(0.0f, 0.0f, 0.0f);
                step = SbVec3f(0.0f, yaxis * finalMovSpeed, 0.0f);
                float z0 = mat02;
                float z2 = mat22;
                step = step + SbVec3f(xaxis * z2 * finalMovSpeed, 0.0f, -xaxis * z0 * finalMovSpeed);
                transfMod->center.setValue(hmdpos);
                transfMod->translation.setValue(step);
                if (!mXRi->isMenuMode()) //do not allow user movement if menumode is active
                {
                    worldTransform->combineLeft(transfMod);
                }


            }
            if (i == secondaryConId){
                SbVec3f step = SbVec3f(0.0f, 0.0f, 0.0f);
                float z0 = mat02;
                float z2 = mat22;
                step = step + SbVec3f(-yaxis * z0 * finalMovSpeed, 0.0f, -yaxis * z2 * finalMovSpeed);
                transfMod->center.setValue(hmdpos);
                transfMod->translation.setValue(step);
                SbRotation worldZrot = SbRotation(SbVec3f(0.0f, 1.0f,  0.0f), -xaxis);
                worldZrot.scaleAngle(0.5f * movSpeed * userRotSpeed);
                transfMod->rotation.setValue(worldZrot);
                if (!mXRi->isMenuMode())
                {
                    worldTransform->combineLeft(transfMod);
                }

            }

        }
        float gqx = conRotat[secondaryConId]->rotation.getValue()[0];
        float gqy = conRotat[secondaryConId]->rotation.getValue()[1];
        float gqz = conRotat[secondaryConId]->rotation.getValue()[2];
        float gqw = conRotat[secondaryConId]->rotation.getValue()[3];

        float gmat02 = 2*gqx*gqz+2*gqy*gqw;
        float gmat12 = 2*gqy*gqz-2*gqx*gqw;
        float gmat22 = 1-2*gqx*gqx-2*gqy*gqy;

        rayAxis = SbVec3f(gmat02, gmat12, gmat22);

        //XRInteraction
        mXRi->setControllerState(i, conTrans[i], conRotat[i], currTriggerVal[i], xaxis, yaxis);
    }

    for (uint32_t i = 0; i < hands; i++)
    {
        oldTriggerVal[i] = currTriggerVal[i];
    }
}

void CoinXRWidget::updateXrGui()
{
    //picking ray
    SbVec3f startVec = conTrans[secondaryConId]->translation.getValue();
    SbVec3f endVec = conTrans[secondaryConId]->translation.getValue() - rayAxis;


    // do traversal only if trigger pressed (and the press was not stolen by a Python
    // handler, Gui.VR.addEventHandler returning True), because it is expensive
    if (currTriggerVal[secondaryConId] >= 0.5f && !vrTriggerPressStolen[secondaryConId])
    {

        mXRi->findPickedObject(wSep, vpReg,
                                    startVec, endVec, rayAxis,
                                    nearPlane, farPlane,
                                    isNewPickedPoint, pickedPCoords);

    }
    // teleport when trigger is released, unless a Python event handler stole the
    // "trigger_released" event (Gui.VR.addEventHandler returning True)
    const bool triggerReleaseStolen = vrTriggerReleaseStolen[secondaryConId];
    vrTriggerReleaseStolen[secondaryConId] = false;
    if (currTriggerVal[secondaryConId] < 0.5f && isNewPickedPoint == true && !triggerReleaseStolen)
    {
        isNewPickedPoint = false;
        SoTransform *teleportTransf = new SoTransform;
        teleportTransf->translation.setValue(pickedPCoords - camera[0]->position.getValue() + SbVec3f(0.0f, hmdpos[1], 0.0f));
        worldTransform->combineRight(teleportTransf);
    }

    //prepare and execute commands
    mXRi->applyInput(primaryConId);


}

void CoinXRWidget::endXrFrame()
{
    xr::FrameEndInfo frameEndInfo(frameState.predictedDisplayTime, xr::EnvironmentBlendMode::Opaque, 0, nullptr);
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
