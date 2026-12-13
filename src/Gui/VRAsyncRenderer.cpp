#include "PreCompiled.h"
#include "VRAsyncRenderer.h"

#include <QOpenGLContext>
#include <QOffscreenSurface>
#include <QOpenGLFunctions_4_5_Core>
#include <QImage>
#include <algorithm>

#include <Inventor/SoDB.h>
#include <Inventor/SoInput.h>
#include <Inventor/nodes/SoNode.h>
#include <Inventor/nodes/SoShape.h>
#include <Inventor/nodes/SoLineSet.h>
#include <Inventor/nodes/SoIndexedLineSet.h>
#include <Inventor/SoPath.h>
#include <Inventor/actions/SoCallbackAction.h>


#include <Inventor/SbMatrix.h>

namespace {

const char* kVertShader = R"GLSL(#version 330 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aColor;
layout(location=3) in uint aId;
uniform mat4 uViewProj;
uniform mat4 uWorld;
out vec3 vN;
out vec3 vC;
flat out uint vId;
void main() {
    vN = aNormal;
    vC = aColor;
    vId = aId;
    gl_Position = uViewProj * uWorld * vec4(aPos, 1.0);
}
)GLSL";

const char* kFragShader = R"GLSL(#version 330 core
in vec3 vN;
in vec3 vC;
flat in uint vId;
uniform vec3 uLightDir;
out vec4 fragColor;
void main() {
    if (length(vN) < 0.5) {
        // line vertices carry a zero normal: render them unlit
        fragColor = vec4(vC, 1.0);
        return;
    }
    float d = max(dot(normalize(vN), -uLightDir), 0.0);
    vec3 c = vC * (0.25 + 0.75 * d);
    fragColor = vec4(c, 1.0);
}
)GLSL";

GLuint compileShader(QOpenGLFunctions_4_5_Core* gl, GLenum type, const char* src)
{
    GLuint sh = gl->glCreateShader(type);
    gl->glShaderSource(sh, 1, &src, nullptr);
    gl->glCompileShader(sh);
    GLint ok = 0;
    gl->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        gl->glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        qWarning("VRAsyncRenderer: shader compile failed: %s", log);
        gl->glDeleteShader(sh);
        return 0;
    }
    return sh;
}

}  // namespace

VRAsyncRenderer::VRAsyncRenderer() = default;

VRAsyncRenderer::~VRAsyncRenderer()
{
    stop();
}

void VRAsyncRenderer::setShareContext(QOpenGLContext* ctx)
{
    shareCtx = ctx;
}

void VRAsyncRenderer::setScene(SoNode* root, const SbViewportRegion& vp)
{
    scene = root;
    vpReg = vp;
}

void VRAsyncRenderer::setTarget(unsigned tex, int w, int h)
{
    colorTex = tex;
    width = w;
    height = h;
}

void VRAsyncRenderer::setEyeViewProj(int eye, const float m[16])
{
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(eyeViewProj[eye], m, sizeof(float) * 16);
}

void VRAsyncRenderer::setWorldMatrix(const float m[16])
{
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(worldM, m, sizeof(float) * 16);
}

void VRAsyncRenderer::setRay(int hand, const float origin[3], const float dir[3], float length)
{
    if (hand < 0 || hand > 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(rayOrigin[hand], origin, sizeof(float) * 3);
    memcpy(rayDir[hand], dir, sizeof(float) * 3);
    rayLen[hand] = length;
}

long VRAsyncRenderer::currentTriangleCount()
{
    std::lock_guard<std::mutex> lock(batchMutex);
    return currentTris;
}

long VRAsyncRenderer::currentLineVertexCount()
{
    std::lock_guard<std::mutex> lock(batchMutex);
    return currentLineVerts;
}

uint32_t VRAsyncRenderer::objectIdForPath(const SoPath* path)
{
    uint32_t id = 0;
    if (path && path->getLength() > 0) {
        const SoNode* owner = path->getTail();
        std::lock_guard<std::mutex> idLock(idMutex);
        auto it = idRegistry.find(owner);
        if (it == idRegistry.end()) {
            id = static_cast<uint32_t>(idRegistry.size() + 1);
            idRegistry.emplace(owner, id);
        }
        else {
            id = it->second;
        }
    }
    return id;
}

void VRAsyncRenderer::extractBatch(SoNode* root, Batch& batch)
{
    struct CbCtx {
        VRAsyncRenderer* self;
        Batch* batch;
    } cbCtx {this, &batch};
    SoCallbackAction action(vpReg);
    action.addTriangleCallback(SoShape::getClassTypeId(),
        [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex* v0,
           const SoPrimitiveVertex* v1, const SoPrimitiveVertex* v2) {
            auto* c = static_cast<CbCtx*>(userdata);
            VRAsyncRenderer* self = c->self;
            Batch& batch = *c->batch;
            const SbMatrix mm = a->getModelMatrix();
            const SoPrimitiveVertex* vs[3] = {v0, v1, v2};
            // scene-space position: the world transform node is a sibling of the
            // extracted scene root, so the model matrix here never contains it;
            // locomotion is applied per frame via the uWorld uniform instead
            SbVec3f p[3];
            for (int i = 0; i < 3; i++) {
                mm.multVecMatrix(vs[i]->getPoint(), p[i]);
            }
            // fallback for sources without normals (e.g. the controller .iv):
            // use the face normal, so the shader does not get a zero vector
            SbVec3f faceN = (p[1] - p[0]).cross(p[2] - p[0]);
            for (int i = 0; i < 3; i++) {
                SbVec3f n;
                mm.multDirMatrix(vs[i]->getNormal(), n);
                if (n.length() < 1e-3f) {
                    n = faceN;
                }
                n.normalize();
                batch.verts.insert(batch.verts.end(),
                                   {p[i][0], p[i][1], p[i][2], n[0], n[1], n[2],
                                    0.7f, 0.7f, 0.75f});
                batch.ids.push_back(self->objectIdForPath(a->getCurPath()));
            }
            batch.vertexCount += 3;
        },
        &cbCtx);
    // solid outlines / edges: view providers store them as SoIndexedLineSet
    // (SoBrepEdgeSet) or plain SoLineSet; both are extracted as line segments
    auto lineCb = [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex* v0,
                     const SoPrimitiveVertex* v1) {
        auto* c = static_cast<CbCtx*>(userdata);
        VRAsyncRenderer* self = c->self;
        Batch& batch = *c->batch;
        const SbMatrix mm = a->getModelMatrix();
        const SoPrimitiveVertex* vs[2] = {v0, v1};
        for (int i = 0; i < 2; i++) {
            SbVec3f p;
            mm.multVecMatrix(vs[i]->getPoint(), p);
            // near-black edge color, matching the Coin default line material
            batch.lineVerts.insert(batch.lineVerts.end(),
                                   {p[0], p[1], p[2], 0.f, 0.f, 0.f,
                                    0.05f, 0.05f, 0.05f});
            batch.lineIds.push_back(self->objectIdForPath(a->getCurPath()));
        }
        batch.lineVertexCount += 2;
    };
    action.addLineSegmentCallback(SoIndexedLineSet::getClassTypeId(), lineCb, &cbCtx);
    action.addLineSegmentCallback(SoLineSet::getClassTypeId(), lineCb, &cbCtx);
    action.apply(root);
}

void VRAsyncRenderer::extractAndPublish()
{
    if (!scene) {
        return;
    }
    Batch batch;
    extractBatch(scene, batch);
    qWarning("VRAsyncRenderer: extracted %zu triangles, %zu line vertices, %zu objects",
             batch.vertexCount / 3, batch.lineVertexCount, idRegistry.size());

    {
        std::lock_guard<std::mutex> lock(batchMutex);
        pending = std::move(batch);
        hasPending = true;
    }
    go.release();
}

bool VRAsyncRenderer::loadControllerModel(const char* path)
{
    SoInput input;
    if (!input.openFile(path)) {
        qWarning("VRAsyncRenderer: cannot open controller model %s", path);
        return false;
    }
    SoNode* node = SoDB::readAll(&input);
    input.closeFile();
    if (!node) {
        qWarning("VRAsyncRenderer: cannot parse controller model %s", path);
        return false;
    }
    ctrlScene = node;
    Batch batch;
    extractBatch(node, batch);
    qWarning("VRAsyncRenderer: controller model %s: %zu triangles, %zu line vertices",
             path, batch.vertexCount / 3, batch.lineVertexCount);
    std::lock_guard<std::mutex> lock(batchMutex);
    ctrlBatch = std::move(batch);
    hasCtrlBatch = true;
    return true;
}

void VRAsyncRenderer::setControllerPose(int hand, const float m[16])
{
    if (hand < 0 || hand > 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(ctrlPose[hand], m, sizeof(float) * 16);
}

bool VRAsyncRenderer::waitDone()
{
    return done.tryAcquire(1, 5000);
}

void VRAsyncRenderer::stop()
{
    quitFlag = true;
    go.release();
    wait(5000);
}

void VRAsyncRenderer::run()
{
    QOffscreenSurface surface;
    surface.setFormat(shareCtx->format());
    surface.create();
    QOpenGLContext ctx;
    ctx.setShareContext(shareCtx);
    ctx.setFormat(shareCtx->format());
    ctx.create();
    ctx.makeCurrent(&surface);

    QOpenGLFunctions_4_5_Core gl;
    gl.initializeOpenGLFunctions();

    GLuint vs = compileShader(&gl, GL_VERTEX_SHADER, kVertShader);
    GLuint fs = compileShader(&gl, GL_FRAGMENT_SHADER, kFragShader);
    GLuint prog = gl.glCreateProgram();
    gl.glAttachShader(prog, vs);
    gl.glAttachShader(prog, fs);
    gl.glLinkProgram(prog);
    GLint ok = 0;
    gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        gl.glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        qWarning("VRAsyncRenderer: program link failed: %s", log);
    }
    gl.glDeleteShader(vs);
    gl.glDeleteShader(fs);
    const GLint uViewProj = gl.glGetUniformLocation(prog, "uViewProj");
    const GLint uWorld = gl.glGetUniformLocation(prog, "uWorld");
    const GLint uLightDir = gl.glGetUniformLocation(prog, "uLightDir");

    GLuint vboAttrs = 0, vboIds = 0, vao = 0, fbo = 0, rboDepthLocal = 0;
    GLuint vboLineAttrs = 0, vboLineIds = 0, vaoLines = 0;
    GLuint vboRayAttrs = 0, vboRayIds = 0, vaoRay = 0;
    GLuint vboCtrlAttrs = 0, vboCtrlIds = 0, vaoCtrl = 0;
    GLuint vboCtrlLineAttrs = 0, vboCtrlLineIds = 0, vaoCtrlLines = 0;
    gl.glGenVertexArrays(1, &vao);
    gl.glGenBuffers(1, &vboAttrs);
    gl.glGenBuffers(1, &vboIds);
    gl.glGenVertexArrays(1, &vaoLines);
    gl.glGenBuffers(1, &vboLineAttrs);
    gl.glGenBuffers(1, &vboLineIds);
    gl.glGenVertexArrays(1, &vaoRay);
    gl.glGenBuffers(1, &vboRayAttrs);
    gl.glGenBuffers(1, &vboRayIds);
    gl.glGenVertexArrays(1, &vaoCtrl);
    gl.glGenBuffers(1, &vboCtrlAttrs);
    gl.glGenBuffers(1, &vboCtrlIds);
    gl.glGenVertexArrays(1, &vaoCtrlLines);
    gl.glGenBuffers(1, &vboCtrlLineAttrs);
    gl.glGenBuffers(1, &vboCtrlLineIds);
    // Color target is a texture created on the XR (main) context: textures are shared
    // between contexts of a share group, renderbuffer-attached FBOs are not portable.
    // Depth stays worker-local.
    GLuint rboDepth = 0;
    gl.glGenRenderbuffers(1, &rboDepth);
    rboDepthLocal = rboDepth;
    gl.glBindRenderbuffer(GL_RENDERBUFFER, rboDepth);
    gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    gl.glGenFramebuffers(1, &fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    qWarning("VRAsyncRenderer: curCtx valid=%d", QOpenGLContext::currentContext() ? QOpenGLContext::currentContext()->isValid() : 0);
    GLuint localTex = 0;
    gl.glGenTextures(1, &localTex);
    gl.glBindTexture(GL_TEXTURE_2D, localTex);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    GLuint localFbo = 0;
    gl.glGenFramebuffers(1, &localFbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, localFbo);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, localTex, 0);
    qWarning("VRAsyncRenderer: local fbo status=%x err=%x", gl.glCheckFramebufferStatus(GL_FRAMEBUFFER), gl.glGetError());
    gl.glDeleteFramebuffers(1, &localFbo);
    gl.glDeleteTextures(1, &localTex);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    qWarning("VRAsyncRenderer: isTexture(color)=%d w=%d h=%d", gl.glIsTexture(colorTex), width, height);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex, 0);
    qWarning("VRAsyncRenderer: status color-only=%x err=%x", gl.glCheckFramebufferStatus(GL_FRAMEBUFFER), gl.glGetError());
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rboDepth);
    qWarning("VRAsyncRenderer: status color+depth=%x err=%x", gl.glCheckFramebufferStatus(GL_FRAMEBUFFER), gl.glGetError());

    gl.glBindVertexArray(vao);
    const GLsizei stride = 9 * sizeof(float);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // line geometry uses the same vertex layout (pos3 + normal3 + color3 + id)
    gl.glBindVertexArray(vaoLines);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // selection ray: 2 vertices updated per frame (dynamic), same layout
    gl.glBindVertexArray(vaoRay);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayAttrs);
    gl.glBufferData(GL_ARRAY_BUFFER, 2 * 9 * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayIds);
    gl.glBufferData(GL_ARRAY_BUFFER, 2 * sizeof(uint32_t), nullptr, GL_DYNAMIC_DRAW);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // controller model: same layout as the scene batches
    gl.glBindVertexArray(vaoCtrl);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    gl.glBindVertexArray(vaoCtrlLines);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlLineAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlLineIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);

    ready.release();

    Batch local;
    bool uploaded = false;
    Batch ctrlLocal;
    bool ctrlUploaded = false;
    bool ctrlGpuUploaded = false;
    long frameNo = 0;
    for (;;) {
        go.acquire();
        if (quitFlag) {
            break;
        }
        ctx.makeCurrent(&surface);
        {
            std::lock_guard<std::mutex> lock(batchMutex);
            if (hasPending) {
                current = std::move(pending);
                hasPending = false;
                hasCurrent = true;
                currentTris = static_cast<long>(current.vertexCount / 3);
                currentLineVerts = static_cast<long>(current.lineVertexCount);
                local = current;
                uploaded = false;
            }
            if (hasCtrlBatch && !ctrlUploaded) {
                ctrlLocal = ctrlBatch;
                ctrlUploaded = true;
            }
        }
        gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        if (!uploaded) {
            if (local.vertexCount > 0) {
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboAttrs);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(local.verts.size() * sizeof(float)),
                                local.verts.data(), GL_STATIC_DRAW);
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboIds);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(local.ids.size() * sizeof(uint32_t)),
                                local.ids.data(), GL_STATIC_DRAW);
            }
            if (local.lineVertexCount > 0) {
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineAttrs);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(local.lineVerts.size() * sizeof(float)),
                                local.lineVerts.data(), GL_STATIC_DRAW);
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineIds);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(local.lineIds.size() * sizeof(uint32_t)),
                                local.lineIds.data(), GL_STATIC_DRAW);
            }
            uploaded = true;
        }
        if (ctrlUploaded && !ctrlGpuUploaded) {
            if (ctrlLocal.vertexCount > 0) {
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlAttrs);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(ctrlLocal.verts.size() * sizeof(float)),
                                ctrlLocal.verts.data(), GL_STATIC_DRAW);
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlIds);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(ctrlLocal.ids.size() * sizeof(uint32_t)),
                                ctrlLocal.ids.data(), GL_STATIC_DRAW);
            }
            if (ctrlLocal.lineVertexCount > 0) {
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlLineAttrs);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(ctrlLocal.lineVerts.size() * sizeof(float)),
                                ctrlLocal.lineVerts.data(), GL_STATIC_DRAW);
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlLineIds);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(ctrlLocal.lineIds.size() * sizeof(uint32_t)),
                                ctrlLocal.lineIds.data(), GL_STATIC_DRAW);
            }
            ctrlGpuUploaded = true;
        }
        gl.glEnable(GL_DEPTH_TEST);
        gl.glEnable(GL_CULL_FACE);
        gl.glClearColor(0.0f, 0.0f, 0.8f, 1.0f);
        gl.glUseProgram(prog);
        gl.glUniform3f(uLightDir, -0.4f, 0.8f, 0.45f);
        float wm[16];
        {
            std::lock_guard<std::mutex> lock(batchMutex);
            memcpy(wm, worldM, sizeof(wm));
        }
        gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wm);
        frameNo++;

        if (frameNo % 40 == 0) {
            qWarning("VRAsyncRenderer: frame worldM tx=%f ty=%f tz=%f", wm[12], wm[13], wm[14]);
        }
        const int halfW = width / 2;
        for (int eye = 0; eye < 2; eye++) {
            const int x0 = eye * halfW;
            gl.glViewport(x0, 0, halfW, height);
            gl.glScissor(x0, 0, halfW, height);
            gl.glEnable(GL_SCISSOR_TEST);
            gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            float m[16];
            {
                std::lock_guard<std::mutex> lock(batchMutex);
                memcpy(m, eyeViewProj[eye], sizeof(m));
            }
            gl.glUniformMatrix4fv(uViewProj, 1, GL_FALSE, m);
            // push filled triangles slightly back so edge lines win the depth test
            gl.glEnable(GL_POLYGON_OFFSET_FILL);
            gl.glPolygonOffset(1.0f, 1.0f);
            gl.glBindVertexArray(vao);
            gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(local.vertexCount));
            gl.glBindVertexArray(0);
            gl.glDisable(GL_POLYGON_OFFSET_FILL);
            if (local.lineVertexCount > 0) {
                gl.glBindVertexArray(vaoLines);
                gl.glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(local.lineVertexCount));
                gl.glBindVertexArray(0);
            }
            // selection rays live in stage space, so draw them with identity world
            {
                float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, ident);
                for (int h = 0; h < 2; h++) {
                    float o[3], d[3], len;
                    {
                        std::lock_guard<std::mutex> lock(batchMutex);
                        memcpy(o, rayOrigin[h], sizeof(o));
                        memcpy(d, rayDir[h], sizeof(d));
                        len = rayLen[h];
                    }
                    if (len <= 0.f) {
                        continue;
                    }
                    // hand 0 cyan, hand 1 yellow; zero normal -> unlit in the shader
                    const float col[2][3] = {{0.2f, 0.7f, 1.0f}, {1.0f, 0.85f, 0.2f}};
                    float rv[2 * 9] = {
                        o[0], o[1], o[2], 0, 0, 0, col[h][0], col[h][1], col[h][2],
                        o[0] + d[0] * len, o[1] + d[1] * len, o[2] + d[2] * len,
                        0, 0, 0, col[h][0], col[h][1], col[h][2]
                    };
                    const uint32_t rid[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayAttrs);
                    gl.glBufferData(GL_ARRAY_BUFFER, sizeof(rv), rv, GL_DYNAMIC_DRAW);
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayIds);
                    gl.glBufferData(GL_ARRAY_BUFFER, sizeof(rid), rid, GL_DYNAMIC_DRAW);
                    gl.glBindVertexArray(vaoRay);
                    gl.glDrawArrays(GL_LINES, 0, 2);
                    gl.glBindVertexArray(0);
                }
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wm);
            }
            // controller model per hand, posed in stage space via uWorld
            if (ctrlGpuUploaded) {
                for (int h = 0; h < 2; h++) {
                    float pm[16];
                    {
                        std::lock_guard<std::mutex> lock(batchMutex);
                        memcpy(pm, ctrlPose[h], sizeof(pm));
                    }
                    gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, pm);
                    gl.glEnable(GL_POLYGON_OFFSET_FILL);
                    gl.glPolygonOffset(1.0f, 1.0f);
                    gl.glBindVertexArray(vaoCtrl);
                    gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(ctrlLocal.vertexCount));
                    gl.glBindVertexArray(0);
                    gl.glDisable(GL_POLYGON_OFFSET_FILL);
                    if (ctrlLocal.lineVertexCount > 0) {
                        gl.glBindVertexArray(vaoCtrlLines);
                        gl.glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(ctrlLocal.lineVertexCount));
                        gl.glBindVertexArray(0);
                    }
                }
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wm);
            }
            if (asyncDebug && eye == 0) {
                // debug: draw the same VBO with identity view-proj
                float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                gl.glUniformMatrix4fv(uViewProj, 1, GL_FALSE, ident);
                gl.glDisable(GL_DEPTH_TEST);
                gl.glBindVertexArray(vao);
                gl.glDrawArrays(GL_TRIANGLES, 0, 3);
                gl.glBindVertexArray(0);
                gl.glEnable(GL_DEPTH_TEST);
            }
        }
        gl.glDisable(GL_SCISSOR_TEST);
        gl.glUseProgram(0);
        const char* shotPath = getenv("WORKER_SHOT");
        if (shotPath && shotPath[0]) {
            std::vector<unsigned char> buf(static_cast<size_t>(width) * height * 4);
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            gl.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
            QImage img(buf.data(), width, height, QImage::Format_RGBA8888);
            img.mirrored(false, true).save(QString::fromUtf8(shotPath));
        }

        ctx.doneCurrent();
        done.release();
    }
    ctx.makeCurrent(&surface);
    gl.glDeleteFramebuffers(1, &fbo);
    gl.glDeleteRenderbuffers(1, &rboDepthLocal);
    gl.glDeleteBuffers(1, &vboAttrs);
    gl.glDeleteBuffers(1, &vboIds);
    gl.glDeleteVertexArrays(1, &vao);
    gl.glDeleteBuffers(1, &vboLineAttrs);
    gl.glDeleteBuffers(1, &vboLineIds);
    gl.glDeleteVertexArrays(1, &vaoLines);
    gl.glDeleteBuffers(1, &vboRayAttrs);
    gl.glDeleteBuffers(1, &vboRayIds);
    gl.glDeleteVertexArrays(1, &vaoRay);
    gl.glDeleteBuffers(1, &vboCtrlAttrs);
    gl.glDeleteBuffers(1, &vboCtrlIds);
    gl.glDeleteVertexArrays(1, &vaoCtrl);
    gl.glDeleteBuffers(1, &vboCtrlLineAttrs);
    gl.glDeleteBuffers(1, &vboCtrlLineIds);
    gl.glDeleteVertexArrays(1, &vaoCtrlLines);
    gl.glDeleteProgram(prog);
    ctx.doneCurrent();
}
