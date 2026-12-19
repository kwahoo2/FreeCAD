#include "PreCompiled.h"
#include "VRAsyncRenderer.h"

#include <QOpenGLContext>
#include <QOffscreenSurface>
#include <QOpenGLFunctions_4_5_Core>
#include <QImage>
#include <algorithm>
#include <array>
#include <map>

#include <Inventor/SoDB.h>
#include <Inventor/SoInput.h>
#include <Inventor/nodes/SoNode.h>
#include <Inventor/nodes/SoShape.h>
#include <Inventor/nodes/SoLineSet.h>
#include <Inventor/nodes/SoIndexedLineSet.h>
#include <Inventor/SoPath.h>
#include <Inventor/actions/SoCallbackAction.h>
#include <Inventor/actions/SoGetBoundingBoxAction.h>
#include <Inventor/nodes/SoGroup.h>
#include <Inventor/nodes/SoSwitch.h>
#include <Inventor/nodes/SoTransform.h>
#include <Inventor/nodes/SoMaterial.h>
#include <Inventor/nodes/SoMaterialBinding.h>
#include <Inventor/nodes/SoBaseColor.h>
#include <Inventor/fields/SoMFInt32.h>
#include <Inventor/fields/SoField.h>



#include <Inventor/SbMatrix.h>

namespace {

const char* kVertShader = R"GLSL(#version 330 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec4 aColor;
layout(location=3) in uint aId;
uniform mat4 uViewProj;
uniform mat4 uWorld;
out vec3 vN;
out vec4 vC;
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
in vec4 vC;
flat in uint vId;
uniform vec3 uLightDir;
uniform uint uHighlightId;
out vec4 fragColor;
void main() {
    // preselection: every primitive sharing the picked id is drawn green
    if (uHighlightId != 0u && vId == uHighlightId) {
        fragColor = vec4(0.1, 1.0, 0.2, 1.0);
        return;
    }
    if (length(vN) < 0.5) {
        // line vertices carry a zero normal: render them unlit
        fragColor = vC;
        return;
    }
    float d = max(dot(normalize(vN), -uLightDir), 0.0);
    vec3 c = vC.rgb * (0.25 + 0.75 * d);
    fragColor = vec4(c, vC.a);
}
)GLSL";

// id pass: write the flat object id into an integer attachment (GPU picking);
// the hit normal is derived on the CPU from the id's stored face normal
const char* kIdFragShader = R"GLSL(#version 330 core
flat in uint vId;
layout(location = 0) out uint fId;
void main() {
    fId = vId;
}
)GLSL";

// read an SoMFInt32 field by name from any shape node (e.g. partIndex on SoBrepFaceSet)
const SoMFInt32* findMFInt32Field(const SoNode* node, const char* name)
{
    if (!node) {
        return nullptr;
    }
    SoField* f = node->getField(SbName(name));
    if (f && f->isOfType(SoMFInt32::getClassTypeId())) {
        return static_cast<const SoMFInt32*>(f);
    }
    return nullptr;
}

// face index of the triIndex-th triangle: partIndex entries are triangle counts per
// face (SoBrepFaceSet semantics); -1 when the shape has no partIndex field
long long facePartOf(const SoNode* node, size_t triIndex)
{
    const SoMFInt32* pi = findMFInt32Field(node, "partIndex");
    if (!pi || pi->getNum() == 0) {
        return -1;
    }
    size_t acc = 0;
    for (int i = 0; i < pi->getNum(); i++) {
        acc += static_cast<size_t>((*pi)[i]);
        if (triIndex < acc) {
            return i;
        }
    }
    return pi->getNum() - 1;
}

// line index of the segIndex-th segment: walk coordIndex (vertex counts, -1 terminated)
long long linePartOf(const SoNode* node, size_t segIndex)
{
    const SoMFInt32* ci = findMFInt32Field(node, "coordIndex");
    if (!ci) {
        return static_cast<long long>(segIndex);
    }
    size_t segs = 0;
    long long line = 0;
    int i = 0;
    while (i < ci->getNum()) {
        int cnt = 0;
        while (i < ci->getNum() && (*ci)[i] >= 0) {
            i++;
            cnt++;
        }
        if (i < ci->getNum()) {
            i++;  // skip the -1 terminator
        }
        const size_t lineSegs = cnt > 0 ? static_cast<size_t>(cnt - 1) : 0;
        if (segIndex < segs + lineSegs) {
            return line;
        }
        segs += lineSegs;
        line++;
    }
    return line > 0 ? line - 1 : 0;
}

// perspective/ortho VP from a camera pose: forward = normalized dir, near/far along -Z.
// Writes a column-major 16-float matrix.
void lookAtVP(const float origin[3], const float dir[3], float halfWidth, float zn, float zf,
              float out[16])
{
    float f[3] = {dir[0], dir[1], dir[2]};
    const float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (fl > 0.f) { f[0] /= fl; f[1] /= fl; f[2] /= fl; }
    float u0[3] = {0.f, 1.f, 0.f};
    if (fabsf(f[1]) > 0.99f) { u0[0] = 1.f; u0[1] = 0.f; u0[2] = 0.f; }
    // r = normalize(f x u0), u = r x f, b = -f
    float r[3] = {f[1] * u0[2] - f[2] * u0[1], f[2] * u0[0] - f[0] * u0[2], f[0] * u0[1] - f[1] * u0[0]};
    const float rl = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (rl > 0.f) { r[0] /= rl; r[1] /= rl; r[2] /= rl; }
    float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
    float b[3] = {-f[0], -f[1], -f[2]};
    // view matrix rows r,u,b; column-major array
    float V[16] = {
        r[0], u[0], b[0], 0.f,
        r[1], u[1], b[1], 0.f,
        r[2], u[2], b[2], 0.f,
        -(r[0] * origin[0] + r[1] * origin[1] + r[2] * origin[2]),
        -(u[0] * origin[0] + u[1] * origin[1] + u[2] * origin[2]),
        -(b[0] * origin[0] + b[1] * origin[1] + b[2] * origin[2]), 1.f
    };
    // glOrtho(-a, a, -a, a, zn, zf), column-major
    const float a = halfWidth;
    float P[16] = {};
    P[0] = 1.f / a;
    P[5] = 1.f / a;
    P[10] = -2.f / (zf - zn);
    P[14] = -(zf + zn) / (zf - zn);
    P[15] = 1.f;
    for (int c = 0; c < 4; c++) {
        for (int rr = 0; rr < 4; rr++) {
            float s = 0.f;
            for (int k = 0; k < 4; k++) {
                s += P[k * 4 + rr] * V[c * 4 + k];
            }
            out[c * 4 + rr] = s;
        }
    }
}

// procedural icosphere marker: pos3 + normal3 + color3 per vertex, orange, unlit
void buildIcosphere(float radius, int subdivisions, std::vector<float>& verts, std::vector<uint32_t>& ids)
{
    const float t = (1.f + sqrtf(5.f)) / 2.f;
    std::vector<std::array<float, 3>> base = {
        {-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0},
        {0, -1, t}, {0, 1, t}, {0, -1, -t}, {0, 1, -t},
        {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}
    };
    for (auto& v : base) {
        const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        v[0] /= l; v[1] /= l; v[2] /= l;
    }
    std::vector<std::array<int, 3>> faces = {
        {0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11},
        {1, 5, 9}, {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8},
        {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8}, {3, 8, 9},
        {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}
    };
    for (int s = 0; s < subdivisions; s++) {
        std::map<std::pair<int, int>, int> midpointCache;
        std::vector<std::array<int, 3>> newFaces;
        auto midpoint = [&](int a, int b) -> int {
            auto key = std::minmax(a, b);
            auto it = midpointCache.find(key);
            if (it != midpointCache.end()) {
                return it->second;
            }
            std::array<float, 3> m = {
                (base[a][0] + base[b][0]) / 2.f,
                (base[a][1] + base[b][1]) / 2.f,
                (base[a][2] + base[b][2]) / 2.f
            };
            const float l = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
            m[0] /= l; m[1] /= l; m[2] /= l;
            base.push_back(m);
            const int idx = static_cast<int>(base.size()) - 1;
            midpointCache[key] = idx;
            return idx;
        };
        for (auto& f : faces) {
            const int ab = midpoint(f[0], f[1]);
            const int bc = midpoint(f[1], f[2]);
            const int ca = midpoint(f[2], f[0]);
            newFaces.push_back({f[0], ab, ca});
            newFaces.push_back({f[1], bc, ab});
            newFaces.push_back({f[2], ca, bc});
            newFaces.push_back({ab, bc, ca});
        }
        faces = std::move(newFaces);
    }
    for (auto& f : faces) {
        for (int k = 0; k < 3; k++) {
            const auto& v = base[f[k]];
            // zero normal -> the shader renders the marker unlit
            verts.insert(verts.end(), {v[0] * radius, v[1] * radius, v[2] * radius,
                                       0.f, 0.f, 0.f, 1.0f, 0.35f, 0.1f, 1.0f});
            ids.push_back(0xFFFFFFFEu);
        }
    }
}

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

VRAsyncRenderer::VRAsyncRenderer()
    : mainThreadId(std::this_thread::get_id())
{
    for (int i = 0; i < 4; i++) {
        for (int c = 0; c < 4; c++)
            menuPoseM[i][c * 4 + c] = 1.0f;
    }
}

VRAsyncRenderer::~VRAsyncRenderer()
{
    stop();
    std::lock_guard<std::mutex> lock(extractMutex);
    extractQueue.clear();  // ExtractUnit dtors unref the paths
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

void VRAsyncRenderer::setTarget(unsigned tex, unsigned depth, int w, int h)
{
    colorTex = tex;
    depthTex = depth;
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

void VRAsyncRenderer::setRayVisible(int hand, bool visible)
{
    if (hand < 0 || hand > 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(batchMutex);
    rayVisible[hand] = visible;
}

void VRAsyncRenderer::setRayHit(int hand, const float point[3], bool valid)
{
    if (hand < 0 || hand > 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(rayHit[hand], point, sizeof(float) * 3);
    rayHitValid[hand] = valid;
}

void VRAsyncRenderer::setBuilderRay(const float point[3], bool valid)
{
    std::lock_guard<std::mutex> lock(batchMutex);
    builderRayActive = valid;
    if (valid) {
        memcpy(builderRayPoint, point, sizeof(float) * 3);
    }
}

void VRAsyncRenderer::getRayState(bool* visible, bool* clipped, float end[3])
{
    std::lock_guard<std::mutex> lock(batchMutex);
    *visible = lastRayVisible;
    *clipped = lastRayClipped;
    memcpy(end, lastRayEnd, sizeof(float) * 3);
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

uint32_t VRAsyncRenderer::primitiveId(const SoPath* path, long long part, bool isLine,
                                      const float* faceNormal)
{
    const SoNode* node = (path && path->getLength() > 0) ? path->getTail() : nullptr;
    std::lock_guard<std::mutex> idLock(idMutex);
    auto& sub = idRegistry[node];
    auto it = sub.find(part);
    if (it != sub.end()) {
        return it->second;
    }
    const uint32_t id = static_cast<uint32_t>(totalIds + 1);
    totalIds++;
    sub.emplace(part, id);
    idPartInfo.emplace(id, std::make_pair(part, isLine));
    if (faceNormal) {
        idNormals.emplace(id, std::array<float, 3>{{faceNormal[0], faceNormal[1], faceNormal[2]}});
    }
    if (path) {
        // GUI label lookup is main-thread only; scene leaves are pre-resolved in
        // startExtraction(), other paths (e.g. the controller model) are extracted
        // on the main thread and can call the resolver directly
        auto lit = leafLabels.find(node);
        if (lit != leafLabels.end()) {
            idLabels.emplace(id, lit->second);
        }
        else if (labelResolver && std::this_thread::get_id() == mainThreadId) {
            idLabels.emplace(id, labelResolver(path));
        }
    }
    return id;
}

std::string VRAsyncRenderer::labelForId(uint32_t id)
{
    std::lock_guard<std::mutex> idLock(idMutex);
    auto it = idLabels.find(id);
    return it != idLabels.end() ? it->second : std::string();
}

long long VRAsyncRenderer::partForId(uint32_t id, bool* isLine)
{
    std::lock_guard<std::mutex> idLock(idMutex);
    auto it = idPartInfo.find(id);
    if (it == idPartInfo.end()) {
        if (isLine) {
            *isLine = false;
        }
        return -1;
    }
    if (isLine) {
        *isLine = it->second.second;
    }
    return it->second.first;
}

struct VRAsyncRenderer::ExtractCbCtx {
    VRAsyncRenderer* self;
    Batch* batch;
    std::unordered_map<const SoNode*, size_t> triCounter;
    std::unordered_map<const SoNode*, size_t> segCounter;
    const SoNode* curMat = nullptr;        // current SoMaterial (transparency source)
    const SoNode* curMatBinding = nullptr; // current SoMaterialBinding
    const SoNode* curColor = nullptr;      // last SoBaseColor or SoMaterial (color source;
                                           // both write the same diffuse-color element)
};

void VRAsyncRenderer::setupExtractCallbacks(SoCallbackAction& action, ExtractCbCtx& cbCtx)
{
    // track the current material/binding so triangle colors and transparency come
    // from the model instead of a hardcoded gray
    action.addPreCallback(SoMaterial::getClassTypeId(),
        [](void* userdata, SoCallbackAction*, const SoNode* node) -> SoCallbackAction::Response {
            auto* c = static_cast<ExtractCbCtx*>(userdata);
            c->curMat = node;
            c->curColor = node;
            return SoCallbackAction::CONTINUE;
        }, &cbCtx);
    action.addPreCallback(SoMaterialBinding::getClassTypeId(),
        [](void* userdata, SoCallbackAction*, const SoNode* node) -> SoCallbackAction::Response {
            static_cast<ExtractCbCtx*>(userdata)->curMatBinding = node;
            return SoCallbackAction::CONTINUE;
        }, &cbCtx);
    action.addPreCallback(SoBaseColor::getClassTypeId(),
        [](void* userdata, SoCallbackAction*, const SoNode* node) -> SoCallbackAction::Response {
            static_cast<ExtractCbCtx*>(userdata)->curColor = node;
            return SoCallbackAction::CONTINUE;
        }, &cbCtx);
    action.addTriangleCallback(SoShape::getClassTypeId(),
        [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex* v0,
           const SoPrimitiveVertex* v1, const SoPrimitiveVertex* v2) {
            auto* c = static_cast<ExtractCbCtx*>(userdata);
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
            const bool hasFaceN = faceN.normalize() > 0.f;
            const SoPath* curPath = a->getCurPath();
            const SoNode* owner = curPath ? curPath->getTail() : nullptr;
            const size_t t = c->triCounter[owner]++;
            // color/alpha follow Coin's state elements: SoBaseColor and
            // SoMaterial.diffuseColor write the same element, so the last one in
            // traversal order wins for the color; transparency is only written by
            // SoMaterial and must not be suppressed by a pending SoBaseColor
            SbColor col(0.7f, 0.7f, 0.75f);
            float alpha = 1.0f;
            int binding = SoMaterialBinding::OVERALL;
            if (c->curMatBinding) {
                binding = static_cast<const SoMaterialBinding*>(c->curMatBinding)->value.getValue();
            }
            size_t mi = 0;
            if (binding == SoMaterialBinding::PER_FACE ||
                binding == SoMaterialBinding::PER_FACE_INDEXED) {
                mi = t;
            }
            else if (binding == SoMaterialBinding::PER_VERTEX ||
                     binding == SoMaterialBinding::PER_VERTEX_INDEXED) {
                mi = static_cast<size_t>(std::max(0, vs[0]->getMaterialIndex()));
            }
            if (c->curColor) {
                if (auto* bc = dynamic_cast<const SoBaseColor*>(c->curColor)) {
                    if (bc->rgb.getNum() > 0)
                        col = bc->rgb[0];
                }
                else if (auto* m = dynamic_cast<const SoMaterial*>(c->curColor)) {
                    const SoMFColor& dc = m->diffuseColor;
                    if (dc.getNum() > 0)
                        col = dc[static_cast<int>(mi < static_cast<size_t>(dc.getNum()) ? mi : 0)];
                }
            }
            if (c->curMat) {
                auto* m = static_cast<const SoMaterial*>(c->curMat);
                const SoMFFloat& tr = m->transparency;
                if (tr.getNum() > 0) {
                    const int ti = static_cast<int>(mi < static_cast<size_t>(tr.getNum()) ? mi : 0);
                    alpha = 1.0f - std::min(1.0f, std::max(0.0f, tr[ti]));
                }
            }
            // faceN (scene space) is stored per group id as the pick-hit normal
            const uint32_t id = self->primitiveId(curPath, facePartOf(owner, t), false,
                                                  hasFaceN ? &faceN[0] : nullptr);
            // transparent triangles go to a separate buffer, drawn blended after the
            // opaque pass with the depth write disabled
            const bool transparent = alpha < 1.0f;
            std::vector<float>& dstVerts = transparent ? batch.tverts : batch.verts;
            std::vector<uint32_t>& dstIds = transparent ? batch.tids : batch.ids;
            for (int i = 0; i < 3; i++) {
                SbVec3f n;
                mm.multDirMatrix(vs[i]->getNormal(), n);
                if (n.length() < 1e-3f) {
                    n = faceN;
                }
                n.normalize();
                dstVerts.insert(dstVerts.end(),
                                {p[i][0], p[i][1], p[i][2], n[0], n[1], n[2],
                                 col[0], col[1], col[2], alpha});
                dstIds.push_back(id);
            }
            if (transparent) {
                batch.tvertexCount += 3;
            }
            else {
                batch.vertexCount += 3;
            }
        },
        &cbCtx);
    // solid outlines / edges: view providers store them as SoIndexedLineSet
    // (SoBrepEdgeSet) or plain SoLineSet; both are extracted as line segments
    auto lineCb = [](void* userdata, SoCallbackAction* a, const SoPrimitiveVertex* v0,
                     const SoPrimitiveVertex* v1) {
        auto* c = static_cast<ExtractCbCtx*>(userdata);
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
                                    0.05f, 0.05f, 0.05f, 1.0f});
        }
        const SoPath* curPath = a->getCurPath();
        const SoNode* owner = curPath ? curPath->getTail() : nullptr;
        const size_t s = c->segCounter[owner]++;
        const uint32_t id = self->primitiveId(curPath, linePartOf(owner, s), true);
        for (int i = 0; i < 2; i++) {
            batch.lineIds.push_back(id);
        }
        batch.lineVertexCount += 2;
    };
    action.addLineSegmentCallback(SoIndexedLineSet::getClassTypeId(), lineCb, &cbCtx);
    action.addLineSegmentCallback(SoLineSet::getClassTypeId(), lineCb, &cbCtx);
}

void VRAsyncRenderer::extractBatch(SoNode* root, Batch& batch)
{
    SoCallbackAction action(vpReg);
    ExtractCbCtx ctx {this, &batch, {}, {}};
    setupExtractCallbacks(action, ctx);
    action.apply(root);
}

void VRAsyncRenderer::extractBatchPath(SoPath* path, const SoNode* mat,
                                      const SoNode* matBinding, const SoNode* baseColor,
                                      Batch& batch)
{
    SoCallbackAction action(vpReg);
    ExtractCbCtx ctx {this, &batch, {}, {}, mat, matBinding, baseColor ? baseColor : mat};
    setupExtractCallbacks(action, ctx);
    action.apply(path);
}

namespace {

// DFS collecting SoPaths to geometry leaves (shapes, line sets). Paths stay rooted
// at the real scene root, so primitive-id and label resolution keep working.
// Coin state nodes (SoMaterial/SoMaterialBinding/SoBaseColor) that precede a child
// in a group apply to it and everything after, so they are accumulated into the
// unit's state. ignoreSwitch collects switch children even when the switch is off
// (VR menus: visibility is handled at draw time, not at extraction).
void collectLeafPaths(SoNode* node, SoPath* path, float rank,
                      VRAsyncRenderer::ExtractUnit st,
                      std::vector<VRAsyncRenderer::ExtractUnit>& out,
                      bool ignoreSwitch,
                      const std::vector<SoNode*>& skip)
{
    // edit mode: subtrees rendered live by the main thread are left out of the
    // extracted (static) batch
    if (std::find(skip.begin(), skip.end(), node) != skip.end())
        return;
    if (auto* g = dynamic_cast<SoGroup*>(node)) {
        if (!ignoreSwitch) {
            if (auto* sw = dynamic_cast<SoSwitch*>(node)) {
                const int w = sw->whichChild.getValue();
                if (w == SO_SWITCH_NONE)
                    return;
                if (w != SO_SWITCH_ALL && w != SO_SWITCH_INHERIT) {
                    if (w < 0 || w >= g->getNumChildren())
                        return;
                    SoPath* cp = new SoPath(*path);
                    cp->append(g->getChild(w));
                    collectLeafPaths(g->getChild(w), cp, rank, st, out, ignoreSwitch, skip);
                    cp->unref();
                    return;
                }
            }
        }
        for (int i = 0; i < g->getNumChildren(); i++) {
            SoNode* ch = g->getChild(i);
            if (ch->isOfType(SoMaterial::getClassTypeId())) {
                st.mat = ch;
                continue;
            }
            if (ch->isOfType(SoMaterialBinding::getClassTypeId())) {
                st.matBinding = ch;
                continue;
            }
            if (ch->isOfType(SoBaseColor::getClassTypeId())) {
                st.baseColor = ch;
                continue;
            }
            SoPath* cp = new SoPath(*path);
            cp->append(ch);
            collectLeafPaths(ch, cp, rank, st, out, ignoreSwitch, skip);
            cp->unref();
        }
        return;
    }
    if (node->isOfType(SoShape::getClassTypeId()) ||
        node->isOfType(SoLineSet::getClassTypeId()) ||
        node->isOfType(SoIndexedLineSet::getClassTypeId())) {
        st.path = new SoPath(*path);
        st.rank = rank;
        out.push_back(std::move(st));
    }
}

}

void VRAsyncRenderer::startExtraction(SoNode* root, const float headPos[3], bool reset)
{
    std::lock_guard<std::mutex> lock(extractMutex);
    extractQueue.clear();
    extractIdx = 0;
    extractFinished = false;
    sceneDirty = false;
    const uint64_t gen = ++extractGen;
    {
        std::lock_guard<std::mutex> block(batchMutex);
        if (reset && renderedGen > 0) {
            // double-buffered re-extraction: the worker keeps rendering the old
            // batch (renderedGen) until this generation is fully extracted, then
            // swaps -- no flicker while the scene is rebuilt
            shadowActive = true;
            shadowReady = false;
            shadowGen = gen;
        }
        else {
            shadowActive = false;
            renderedGen = gen;  // first extraction: progressive load into `local`
            // chunks stream in baked with the live node values; track the scale
            // this generation started with (a slider move mid-load queues a
            // re-extraction via vrSetModelScale, see extracting())
            bakedModelScale.store(pendingBakedScale.load());
        }
    }
    if (!root) {
        extractFinished = true;
        return;
    }
    // rank top-level objects by bbox-center distance to the head so the visible
    // area is queued first; leaf paths inherit their ancestor's rank
    std::vector<std::pair<float, SoNode*>> items;
    if (auto* g = dynamic_cast<SoGroup*>(root)) {
        if (!reset) {
            // first extraction: rank top-level objects by bbox-center distance to the
            // head so the visible area is queued first (progressive loading); skipped
            // on re-extraction -- the bbox pass costs a full traversal on this thread
            for (int i = 0; i < g->getNumChildren(); i++) {
                SoNode* child = g->getChild(i);
                SoGetBoundingBoxAction bboxAct(vpReg);
                bboxAct.apply(child);
                SbVec3f c = bboxAct.getBoundingBox().getCenter();
                float dx = c[0] - headPos[0], dy = c[1] - headPos[1], dz = c[2] - headPos[2];
                items.push_back({dx * dx + dy * dy + dz * dz, child});
            }
        }
        else {
            for (int i = 0; i < g->getNumChildren(); i++)
                items.push_back({0.0f, g->getChild(i)});
        }
    }
    else {
        items.push_back({0.0f, root});
    }
    std::sort(items.begin(), items.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<ExtractUnit> units;
    for (auto& it : items) {
        SoPath* p = new SoPath();
        p->setHead(root);
        p->append(it.second);
        collectLeafPaths(it.second, p, it.first, ExtractUnit{}, units, false, skipSubtrees);
        p->unref();
    }
    std::stable_sort(units.begin(), units.end(),
                     [](const auto& a, const auto& b) { return a.rank < b.rank; });
    for (auto& u : units) {
        u.gen = gen;
        extractQueue.push_back(std::move(u));
    }
    // resolve document-object labels here on the main thread (the resolver calls
    // GUI APIs); the extractor thread only looks them up by leaf node
    if (labelResolver) {
        std::lock_guard<std::mutex> idLock(idMutex);
        for (auto& u : extractQueue)
            leafLabels[u.path->getTail()] = labelResolver(u.path);
    }
    qWarning("VRAsyncRenderer: extraction queued %zu geometry leaves", extractQueue.size());
    if (!extractor.joinable())
        extractor = std::thread(&VRAsyncRenderer::extractorLoop, this);
    extractCv.notify_all();
}

void VRAsyncRenderer::extractorLoop()
{
    size_t logged = 0;
    for (;;) {
        ExtractUnit unit;
        {
            std::unique_lock<std::mutex> lock(extractMutex);
            extractCv.wait(lock, [this] {
                return extractStop || extractIdx < extractQueue.size();
            });
            if (extractStop)
                return;
            unit = std::move(extractQueue[extractIdx++]);
            if (extractIdx >= extractQueue.size())
                extractFinished = true;
        }
        Batch b;
        // No coarse scene-action mutex here: SoFCSelectionRoot guards its
        // per-action stack map internally (ActionStacksMutex), and a
        // SoCallbackAction traversal only dispatches to callback() virtuals,
        // which never touch the selection roots' contextMap/SelStack (main
        // thread only). Holding a scene-wide lock for a whole leaf made the
        // GUI thread stall ~1 s during re-extractions.
        extractBatchPath(unit.path, unit.mat, unit.matBinding, unit.baseColor, b);
        if (b.vertexCount > 0 || b.tvertexCount > 0 || b.lineVertexCount > 0) {
            std::lock_guard<std::mutex> lock(batchMutex);
            pendingChunks.push_back({unit.gen, std::move(b)});
            hasPending = true;
        }
        bool finished;
        {
            std::lock_guard<std::mutex> lock(extractMutex);
            finished = extractFinished;
        }
        if (finished) {
            // the queue held only the current generation, so extractFinished means
            // it is complete; the worker may swap the shadow batch in
            std::lock_guard<std::mutex> lock(batchMutex);
            if (shadowActive)
                shadowReady = true;
        }
        if (extractIdx - logged >= 20 || extractFinished) {
            qWarning("VRAsyncRenderer: extraction progress %zu/%zu leaves (%zu tris so far)",
                     extractIdx, extractQueue.size(), static_cast<long>(currentTriangleCount()));
            logged = extractIdx;
        }
    }
}

bool VRAsyncRenderer::extractionDone()
{
    std::lock_guard<std::mutex> lock(extractMutex);
    return extractFinished;
}

int VRAsyncRenderer::addMenuScene(SoNode* node)
{
    std::lock_guard<std::mutex> lock(menuMutex);
    for (size_t i = 0; i < menuScenes.size(); i++) {
        if (menuScenes[i] == node)
            return static_cast<int>(i);
    }
    if (menuScenes.size() >= 4)
        return -1;
    menuScenes.push_back(node);
    menuDirty = true;
    return static_cast<int>(menuScenes.size()) - 1;
}

bool VRAsyncRenderer::hasMenuScene(SoNode* node)
{
    std::lock_guard<std::mutex> lock(menuMutex);
    for (auto* s : menuScenes) {
        if (s == node)
            return true;
    }
    return false;
}

bool VRAsyncRenderer::extractMenusIfDirty()
{
    std::vector<SoNode*> scenes;
    {
        std::lock_guard<std::mutex> lock(menuMutex);
        if (!menuDirty)
            return false;
        menuDirty = false;
        scenes = menuScenes;
    }
    // menus are small: extract whole subtrees on the main thread (the label
    // resolver is main-thread only). Per-path extraction would miss sibling state
    // nodes (SoCoordinate3 next to the SoFaceSet quads), so traverse the whole
    // subtree. Switch states are respected during extraction (SoCallbackAction
    // honors SoSwitch): a hidden menu or a hidden button (per-button visibility
    // switch) stays out of the batch -- Python notifies menuContentChanged() on
    // every visibility change, so the batch is re-extracted when a menu or
    // button is shown again
    std::vector<Batch> chunks;
    for (auto* scene : scenes) {
        Batch b;
        if (scene) {
            // the menu's location SoTransform must NOT be baked into the vertices:
            // the pose is applied per frame at draw time (uWorld = menuPose).
            // Only the pose transform is zeroed -- the direct SoTransform
            // children of the top-level switch(es) under the scene root, exactly
            // the nodes the per-frame pose readback uses -- so per-button
            // location transforms (children of per-button switches) stay intact
            std::vector<SoTransform*> locs;
            std::vector<std::pair<SbVec3f, SbRotation>> oldLoc;
            if (auto* root = dynamic_cast<SoGroup*>(scene)) {
                for (int i = 0; i < root->getNumChildren(); i++) {
                    auto* sw = dynamic_cast<SoSwitch*>(root->getChild(i));
                    if (!sw) {
                        continue;
                    }
                    for (int k = 0; k < sw->getNumChildren(); k++) {
                        if (auto* tr = dynamic_cast<SoTransform*>(sw->getChild(k))) {
                            locs.push_back(tr);
                            oldLoc.push_back({tr->translation.getValue(), tr->rotation.getValue()});
                            tr->translation.setValue(SbVec3f(0.f, 0.f, 0.f));
                            tr->rotation.setValue(SbRotation(0.f, 0.f, 0.f, 1.f));
                        }
                    }
                }
            }
            extractBatch(scene, b);
            for (size_t i = 0; i < locs.size(); i++) {
                locs[i]->translation.setValue(oldLoc[i].first);
                locs[i]->rotation.setValue(oldLoc[i].second);
            }
        }
        chunks.push_back(std::move(b));
    }
    {
        std::lock_guard<std::mutex> lock(batchMutex);
        pendingMenuChunks = std::move(chunks);
        hasMenuBatch = true;
    }
    return true;
}

void VRAsyncRenderer::extractHelpers()
{
    // helpers are tiny and mutated continuously from Python (working plane,
    // polyline preview), so re-extract regularly; SoSwitch visibility is
    // respected as-is -- unlike menus there is no per-frame pose/visibility
    if (!helperScene)
        return;
    Batch b;
    extractBatch(helperScene, b);
    std::lock_guard<std::mutex> lock(batchMutex);
    const bool empty = b.vertexCount == 0 && b.tvertexCount == 0 && b.lineVertexCount == 0;
    if (empty && helpersWereEmpty)
        return;  // idle: nothing new to upload/draw
    helpersWereEmpty = empty;
    pendingHelpers = std::move(b);
    hasHelpers = true;
}

void VRAsyncRenderer::setMenuPose(int index, const float m[16])
{
    if (index < 0 || index >= 4)
        return;
    std::lock_guard<std::mutex> lock(batchMutex);
    memcpy(menuPoseM[index], m, 16 * sizeof(float));
}

void VRAsyncRenderer::setMenuVisible(int index, bool visible)
{
    if (index < 0 || index >= 4)
        return;
    std::lock_guard<std::mutex> lock(batchMutex);
    menuVisible[index] = visible;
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

bool VRAsyncRenderer::getLastPick(uint32_t* id, float point[3], float normal[3])
{
    std::lock_guard<std::mutex> lock(batchMutex);
    if (lastPickId == 0) {
        return false;
    }
    *id = lastPickId;
    memcpy(point, lastPickPoint, sizeof(float) * 3);
    if (normal) {
        memcpy(normal, lastPickNormal, sizeof(float) * 3);
    }
    return true;
}

bool VRAsyncRenderer::waitDone()
{
    return done.tryAcquire(1, 5000);
}

void VRAsyncRenderer::stop()
{
    {
        std::lock_guard<std::mutex> lock(extractMutex);
        extractStop = true;
    }
    extractCv.notify_all();
    if (extractor.joinable())
        extractor.join();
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
    qWarning("VRAsyncRenderer: worker GL renderer: %s | vendor: %s",
             (const char*)gl.glGetString(GL_RENDERER), (const char*)gl.glGetString(GL_VENDOR));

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
    const GLint uHighlightId = gl.glGetUniformLocation(prog, "uHighlightId");

    // id program: same vertex shader, integer fragment output (GPU picking)
    GLuint idFs = compileShader(&gl, GL_FRAGMENT_SHADER, kIdFragShader);
    GLuint idProg = gl.glCreateProgram();
    gl.glAttachShader(idProg, vs);
    gl.glAttachShader(idProg, idFs);
    gl.glLinkProgram(idProg);
    gl.glDeleteShader(idFs);
    const GLint idUViewProj = gl.glGetUniformLocation(idProg, "uViewProj");
    const GLint idUWorld = gl.glGetUniformLocation(idProg, "uWorld");

    // id buffer: 256x256 R32UI id + depth, rendered with the ortho pick camera
    const int idSize = 256;
    GLuint idTex = 0, idFbo = 0, idDepth = 0;
    gl.glGenTextures(1, &idTex);
    gl.glBindTexture(GL_TEXTURE_2D, idTex);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, idSize, idSize, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.glGenRenderbuffers(1, &idDepth);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, idDepth);
    gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, idSize, idSize);
    gl.glGenFramebuffers(1, &idFbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, idFbo);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, idTex, 0);
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, idDepth);
    gl.glDrawBuffer(GL_COLOR_ATTACHMENT0);
    gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
    qWarning("VRAsyncRenderer: id fbo status=%x err=%x", gl.glCheckFramebufferStatus(GL_FRAMEBUFFER), gl.glGetError());


    GLuint vboAttrs = 0, vboIds = 0, vao = 0, fbo = 0, rboDepthLocal = 0;
    GLuint vboTAttrs = 0, vboTIds = 0, vaoT = 0;  // transparent triangles, drawn blended
    GLuint vboLineAttrs = 0, vboLineIds = 0, vaoLines = 0;
    GLuint vboRayAttrs = 0, vboRayIds = 0, vaoRay = 0;
    GLuint vboCtrlAttrs = 0, vboCtrlIds = 0, vaoCtrl = 0;
    GLuint vboCtrlLineAttrs = 0, vboCtrlLineIds = 0, vaoCtrlLines = 0;
    // VR menus: one VAO pair per registered menu scenegraph (max 4)
    GLuint vboMenuAttrs[4] = {}, vboMenuIds[4] = {}, vaoMenu[4] = {};
    GLuint vboMenuLineAttrs[4] = {}, vboMenuLineIds[4] = {}, vaoMenuLines[4] = {};
    // stage-space helpers (working plane, previews): one VAO pair, re-uploaded per frame
    GLuint vboHelperAttrs = 0, vboHelperIds = 0, vaoHelper = 0;
    GLuint vboHelperLineAttrs = 0, vboHelperLineIds = 0, vaoHelperLines = 0;
    gl.glGenVertexArrays(1, &vao);
    gl.glGenBuffers(1, &vboAttrs);
    gl.glGenBuffers(1, &vboIds);
    gl.glGenVertexArrays(1, &vaoT);
    gl.glGenBuffers(1, &vboTAttrs);
    gl.glGenBuffers(1, &vboTIds);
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
    for (int mi = 0; mi < 4; mi++) {
        const GLsizei mstride = 10 * sizeof(float);
        gl.glGenVertexArrays(1, &vaoMenu[mi]);
        gl.glGenBuffers(1, &vboMenuAttrs[mi]);
        gl.glGenBuffers(1, &vboMenuIds[mi]);
        gl.glBindVertexArray(vaoMenu[mi]);
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuAttrs[mi]);
        gl.glEnableVertexAttribArray(0);
        gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(0));
        gl.glEnableVertexAttribArray(1);
        gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(3 * sizeof(float)));
        gl.glEnableVertexAttribArray(2);
        gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(6 * sizeof(float)));
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuIds[mi]);
        gl.glEnableVertexAttribArray(3);
        gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
        gl.glBindVertexArray(0);
        gl.glGenVertexArrays(1, &vaoMenuLines[mi]);
        gl.glGenBuffers(1, &vboMenuLineAttrs[mi]);
        gl.glGenBuffers(1, &vboMenuLineIds[mi]);
        gl.glBindVertexArray(vaoMenuLines[mi]);
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuLineAttrs[mi]);
        gl.glEnableVertexAttribArray(0);
        gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(0));
        gl.glEnableVertexAttribArray(1);
        gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(3 * sizeof(float)));
        gl.glEnableVertexAttribArray(2);
        gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(6 * sizeof(float)));
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuLineIds[mi]);
        gl.glEnableVertexAttribArray(3);
        gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
        gl.glBindVertexArray(0);
    }
    {
        const GLsizei mstride = 10 * sizeof(float);
        gl.glGenVertexArrays(1, &vaoHelper);
        gl.glGenBuffers(1, &vboHelperAttrs);
        gl.glGenBuffers(1, &vboHelperIds);
        gl.glBindVertexArray(vaoHelper);
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperAttrs);
        gl.glEnableVertexAttribArray(0);
        gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(0));
        gl.glEnableVertexAttribArray(1);
        gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(3 * sizeof(float)));
        gl.glEnableVertexAttribArray(2);
        gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(6 * sizeof(float)));
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperIds);
        gl.glEnableVertexAttribArray(3);
        gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
        gl.glBindVertexArray(0);
        gl.glGenVertexArrays(1, &vaoHelperLines);
        gl.glGenBuffers(1, &vboHelperLineAttrs);
        gl.glGenBuffers(1, &vboHelperLineIds);
        gl.glBindVertexArray(vaoHelperLines);
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperLineAttrs);
        gl.glEnableVertexAttribArray(0);
        gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(0));
        gl.glEnableVertexAttribArray(1);
        gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(3 * sizeof(float)));
        gl.glEnableVertexAttribArray(2);
        gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, mstride, reinterpret_cast<void*>(6 * sizeof(float)));
        gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperLineIds);
        gl.glEnableVertexAttribArray(3);
        gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
        gl.glBindVertexArray(0);
    }
    // Color and depth targets are textures created on the XR (main) context:
    // textures are shared between contexts of a share group, renderbuffer-attached
    // FBOs are not portable. Sharing the depth texture lets the main thread
    // depth-test its own geometry (edit mode) against the worker's depth.
    // Fall back to a worker-local renderbuffer when no shared depth was given.
    GLuint rboDepth = 0;
    if (!depthTex) {
        gl.glGenRenderbuffers(1, &rboDepth);
        rboDepthLocal = rboDepth;
        gl.glBindRenderbuffer(GL_RENDERBUFFER, rboDepth);
        gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    }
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
    if (depthTex) {
        gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
    }
    else {
        gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rboDepth);
    }
    qWarning("VRAsyncRenderer: status color+depth=%x err=%x", gl.glCheckFramebufferStatus(GL_FRAMEBUFFER), gl.glGetError());

    gl.glBindVertexArray(vao);
    const GLsizei stride = 10 * sizeof(float);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // transparent triangles use the same vertex layout as the opaque batch
    gl.glBindVertexArray(vaoT);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboTAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboTIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // line geometry uses the same vertex layout (pos3 + normal3 + color4 + id)
    gl.glBindVertexArray(vaoLines);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineAttrs);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboLineIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // selection ray: 2 vertices updated per frame (dynamic), same layout
    gl.glBindVertexArray(vaoRay);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayAttrs);
    gl.glBufferData(GL_ARRAY_BUFFER, 2 * 10 * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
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
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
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
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboCtrlLineIds);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);
    // pick-hit marker: procedural icosphere, posed per frame via uWorld translation
    std::vector<float> markerVerts;
    std::vector<uint32_t> markerIds;
    buildIcosphere(0.02f, 2, markerVerts, markerIds);
    const GLsizei markerVertCount = static_cast<GLsizei>(markerVerts.size() / 10);
    GLuint vboMarkerAttrs = 0, vboMarkerIds = 0, vaoMarker = 0;
    gl.glGenVertexArrays(1, &vaoMarker);
    gl.glGenBuffers(1, &vboMarkerAttrs);
    gl.glGenBuffers(1, &vboMarkerIds);
    gl.glBindVertexArray(vaoMarker);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboMarkerAttrs);
    gl.glBufferData(GL_ARRAY_BUFFER,
                    static_cast<GLsizeiptr>(markerVerts.size() * sizeof(float)),
                    markerVerts.data(), GL_STATIC_DRAW);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(6 * sizeof(float)));
    gl.glBindBuffer(GL_ARRAY_BUFFER, vboMarkerIds);
    gl.glBufferData(GL_ARRAY_BUFFER,
                    static_cast<GLsizeiptr>(markerIds.size() * sizeof(uint32_t)),
                    markerIds.data(), GL_STATIC_DRAW);
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribIPointer(3, 1, GL_UNSIGNED_INT, sizeof(uint32_t), reinterpret_cast<void*>(0));
    gl.glBindVertexArray(0);

    ready.release();

    // appends the [oldCount, newCount) range of an accumulated buffer to its VBO;
    // capacity grows by doubling and reallocation re-sends the whole buffer
    auto appendBuffer = [&](GLuint buf, GLsizeiptr& cap, size_t elemBytes,
                            size_t oldCount, size_t newCount, const void* data) {
        if (newCount <= oldCount)
            return;
        gl.glBindBuffer(GL_ARRAY_BUFFER, buf);
        size_t need = newCount * elemBytes;
        if (need > static_cast<size_t>(cap)) {
            cap = static_cast<GLsizeiptr>(std::max<size_t>(cap * 2, need));
            gl.glBufferData(GL_ARRAY_BUFFER, cap, nullptr, GL_DYNAMIC_DRAW);
            gl.glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(need), data);
        }
        else {
            gl.glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(oldCount * elemBytes),
                               static_cast<GLsizeiptr>((newCount - oldCount) * elemBytes),
                               static_cast<const char*>(data) + oldCount * elemBytes);
        }
    };

    Batch local;
    Batch shadowBatch;               // re-extraction accumulates here until complete
    size_t uploadedVerts = 0;
    size_t uploadedTVerts = 0;
    size_t uploadedLineVerts = 0;
    GLsizeiptr capAttrs = 0, capIds = 0, capTAttrs = 0, capTIds = 0, capLineAttrs = 0, capLineIds = 0;
    std::unordered_map<uint32_t, std::array<float, 3>> idNormalsLocal;
    Batch ctrlLocal;
    bool ctrlUploaded = false;
    bool ctrlGpuUploaded = false;
    std::vector<Batch> menuLocal;      // one batch per registered menu scenegraph
    bool menuGpuUploaded = false;
    Batch helperLocal;               // one batch for the stage-space helpers
    bool helperGpuUploaded = false;
    uint32_t curPickId = 0;
    float prevPickRayO[3] = {1e30f, 1e30f, 1e30f};  // last ray the pick was computed for
    float prevPickRayD[3] = {1e30f, 1e30f, 1e30f};
    bool geomNew = false;                            // new chunks appended this frame
    float curPickPoint[3] = {};
    float curPickNormal[3] = {};
    float curPickDist = 0.f;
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
                std::vector<std::pair<uint64_t, Batch>> chunks;
                chunks.swap(pendingChunks);
                hasPending = false;
                auto appendTo = [](Batch& dst, const Batch& ch) {
                    dst.verts.insert(dst.verts.end(), ch.verts.begin(), ch.verts.end());
                    dst.ids.insert(dst.ids.end(), ch.ids.begin(), ch.ids.end());
                    dst.vertexCount += ch.vertexCount;
                    dst.tverts.insert(dst.tverts.end(), ch.tverts.begin(), ch.tverts.end());
                    dst.tids.insert(dst.tids.end(), ch.tids.begin(), ch.tids.end());
                    dst.tvertexCount += ch.tvertexCount;
                    dst.lineVerts.insert(dst.lineVerts.end(), ch.lineVerts.begin(), ch.lineVerts.end());
                    dst.lineIds.insert(dst.lineIds.end(), ch.lineIds.begin(), ch.lineIds.end());
                    dst.lineVertexCount += ch.lineVertexCount;
                };
                for (auto& pc : chunks) {
                    if (shadowActive && pc.first == shadowGen)
                        appendTo(shadowBatch, pc.second);  // new generation
                    else if (pc.first == renderedGen)
                        appendTo(local, pc.second);         // current generation
                    // else: stale chunk from an abandoned generation, drop it
                }
                if (shadowReady && shadowActive && shadowGen > renderedGen) {
                    if (currentModelScale.load() != pendingBakedScale.load()) {
                        // the scale slider moved while this generation was being
                        // extracted, so its chunks may bake a mix of old/new scales;
                        // drop it -- vrSetModelScale queued a re-extraction
                        // (sceneDirty) that produces a consistent generation, and
                        // the old batch stays on screen meanwhile
                        shadowBatch = Batch{};
                        shadowActive = false;
                        shadowReady = false;
                    }
                    else {
                        // the new extraction is complete: swap atomically, so the old
                        // geometry stays on screen until the new one is ready (no flicker)
                        local = std::move(shadowBatch);
                        shadowBatch = Batch{};
                        renderedGen = shadowGen;
                        shadowActive = false;
                        shadowReady = false;
                        uploadedVerts = 0;
                        uploadedTVerts = 0;
                        uploadedLineVerts = 0;
                        idNormalsLocal = idNormals;
                        // the swapped-in generation baked pendingBakedScale
                        bakedModelScale.store(pendingBakedScale.load());
                    }
                }
                if (!shadowActive) {
                    currentTris = static_cast<long>(local.vertexCount / 3);
                    currentLineVerts = static_cast<long>(local.lineVertexCount);
                    idNormalsLocal = idNormals;
                }
                if (!chunks.empty())
                    geomNew = true;  // geometry changed: force a pick recompute
            }
            if (hasCtrlBatch && !ctrlUploaded) {
                ctrlLocal = ctrlBatch;
                ctrlUploaded = true;
            }
            if (hasMenuBatch) {
                menuLocal = std::move(pendingMenuChunks);
                pendingMenuChunks.clear();
                hasMenuBatch = false;
                menuGpuUploaded = false;
            }
            if (hasHelpers) {
                helperLocal = std::move(pendingHelpers);
                pendingHelpers = Batch{};
                hasHelpers = false;
                helperGpuUploaded = false;
            }
        }
        gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        appendBuffer(vboAttrs, capAttrs, 10 * sizeof(float), uploadedVerts, local.vertexCount, local.verts.data());
        appendBuffer(vboIds, capIds, sizeof(uint32_t), uploadedVerts, local.vertexCount, local.ids.data());
        appendBuffer(vboTAttrs, capTAttrs, 10 * sizeof(float), uploadedTVerts, local.tvertexCount, local.tverts.data());
        appendBuffer(vboTIds, capTIds, sizeof(uint32_t), uploadedTVerts, local.tvertexCount, local.tids.data());
        appendBuffer(vboLineAttrs, capLineAttrs, 10 * sizeof(float), uploadedLineVerts, local.lineVertexCount, local.lineVerts.data());
        appendBuffer(vboLineIds, capLineIds, sizeof(uint32_t), uploadedLineVerts, local.lineVertexCount, local.lineIds.data());
        uploadedVerts = local.vertexCount;
        uploadedTVerts = local.tvertexCount;
        uploadedLineVerts = local.lineVertexCount;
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
        // menu batches are small: re-upload whole buffers on change
        if (!menuGpuUploaded) {
            for (size_t mi = 0; mi < menuLocal.size() && mi < 4; mi++) {
                const Batch& mb = menuLocal[mi];
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuAttrs[mi]);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(mb.verts.size() * sizeof(float)) + mb.tverts.size() * sizeof(float),
                                nullptr, GL_STATIC_DRAW);
                // opaque and transparent parts are stored separately; upload opaque
                // into the main menu buffer (transparent menu faces are rare)
                if (mb.verts.size() > 0) {
                    gl.glBufferSubData(GL_ARRAY_BUFFER, 0,
                                       static_cast<GLsizeiptr>(mb.verts.size() * sizeof(float)),
                                       mb.verts.data());
                }
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuIds[mi]);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>((mb.ids.size() + mb.tids.size()) * sizeof(uint32_t)),
                                nullptr, GL_STATIC_DRAW);
                if (mb.ids.size() > 0) {
                    gl.glBufferSubData(GL_ARRAY_BUFFER, 0,
                                       static_cast<GLsizeiptr>(mb.ids.size() * sizeof(uint32_t)),
                                       mb.ids.data());
                }
                if (mb.tverts.size() > 0) {
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuAttrs[mi]);
                    gl.glBufferSubData(GL_ARRAY_BUFFER,
                                       static_cast<GLsizeiptr>(mb.verts.size() * sizeof(float)),
                                       static_cast<GLsizeiptr>(mb.tverts.size() * sizeof(float)),
                                       mb.tverts.data());
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuIds[mi]);
                    gl.glBufferSubData(GL_ARRAY_BUFFER,
                                       static_cast<GLsizeiptr>(mb.ids.size() * sizeof(uint32_t)),
                                       static_cast<GLsizeiptr>(mb.tids.size() * sizeof(uint32_t)),
                                       mb.tids.data());
                }
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuLineAttrs[mi]);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(mb.lineVerts.size() * sizeof(float)),
                                mb.lineVerts.data(), GL_STATIC_DRAW);
                gl.glBindBuffer(GL_ARRAY_BUFFER, vboMenuLineIds[mi]);
                gl.glBufferData(GL_ARRAY_BUFFER,
                                static_cast<GLsizeiptr>(mb.lineIds.size() * sizeof(uint32_t)),
                                mb.lineIds.data(), GL_STATIC_DRAW);
            }
            menuGpuUploaded = true;
        }
        // helpers change every frame: re-upload the whole (tiny) buffers
        if (!helperGpuUploaded) {
            const Batch& hb = helperLocal;
            gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperAttrs);
            gl.glBufferData(GL_ARRAY_BUFFER,
                            static_cast<GLsizeiptr>((hb.verts.size() + hb.tverts.size()) * sizeof(float)),
                            nullptr, GL_DYNAMIC_DRAW);
            if (hb.verts.size() > 0)
                gl.glBufferSubData(GL_ARRAY_BUFFER, 0,
                                   static_cast<GLsizeiptr>(hb.verts.size() * sizeof(float)),
                                   hb.verts.data());
            if (hb.tverts.size() > 0)
                gl.glBufferSubData(GL_ARRAY_BUFFER,
                                   static_cast<GLsizeiptr>(hb.verts.size() * sizeof(float)),
                                   static_cast<GLsizeiptr>(hb.tverts.size() * sizeof(float)),
                                   hb.tverts.data());
            gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperIds);
            gl.glBufferData(GL_ARRAY_BUFFER,
                            static_cast<GLsizeiptr>((hb.ids.size() + hb.tids.size()) * sizeof(uint32_t)),
                            nullptr, GL_DYNAMIC_DRAW);
            if (hb.ids.size() > 0)
                gl.glBufferSubData(GL_ARRAY_BUFFER, 0,
                                   static_cast<GLsizeiptr>(hb.ids.size() * sizeof(uint32_t)),
                                   hb.ids.data());
            if (hb.tids.size() > 0)
                gl.glBufferSubData(GL_ARRAY_BUFFER,
                                   static_cast<GLsizeiptr>(hb.ids.size() * sizeof(uint32_t)),
                                   static_cast<GLsizeiptr>(hb.tids.size() * sizeof(uint32_t)),
                                   hb.tids.data());
            gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperLineAttrs);
            gl.glBufferData(GL_ARRAY_BUFFER,
                            static_cast<GLsizeiptr>(hb.lineVerts.size() * sizeof(float)),
                            hb.lineVerts.data(), GL_DYNAMIC_DRAW);
            gl.glBindBuffer(GL_ARRAY_BUFFER, vboHelperLineIds);
            gl.glBufferData(GL_ARRAY_BUFFER,
                            static_cast<GLsizeiptr>(hb.lineIds.size() * sizeof(uint32_t)),
                            hb.lineIds.data(), GL_DYNAMIC_DRAW);
            helperGpuUploaded = true;
        }
        gl.glEnable(GL_DEPTH_TEST);
        // No backface culling: Coin renders double-sided by default, and CAD
        // geometry includes open faces (Draft wires with MakeFace, working
        // planes) that must stay visible from both sides. Culling hid them
        // when viewed from behind (and made the id pass miss back-facing
        // triangles, so GPU picking failed from that side too).
        gl.glDisable(GL_CULL_FACE);
        // AR passthrough (setARMode): transparent black background so the
        // camera image shows through; opaque VR keeps the workbench background
        const bool arBg = arMode.load();
        if (arBg)
            gl.glClearColor(0.f, 0.f, 0.f, 0.f);
        else
            gl.glClearColor(0.6f, 0.6f, 0.8f, 1.0f);
        gl.glUseProgram(prog);
        gl.glUniform3f(uLightDir, -0.4f, 0.8f, 0.45f);
        float wm[16];
        {
            std::lock_guard<std::mutex> lock(batchMutex);
            memcpy(wm, worldM, sizeof(wm));
        }
        // draw-time model-scale correction (see setCurrentModelScale in the
        // header): the baked vertices carry the SoScale value of their extraction
        // generation. A uniform scale about the origin commutes with the baked
        // rotation, so the correction is uWorld * diag(k,k,k,1) -- in column-major
        // storage that scales the three basis columns (first 12 floats) and leaves
        // the translation column untouched.
        float wmDraw[16];
        memcpy(wmDraw, wm, sizeof(wmDraw));
        {
            const float baked = bakedModelScale.load();
            const float k = baked > 0.f ? currentModelScale.load() / baked : 1.f;
            if (k != 1.f)
                for (int i = 0; i < 12; i++)
                    wmDraw[i] *= k;
        }
        gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wmDraw);
        frameNo++;

        // Right hand vs menus, resolved every frame after the pick block below:
        // true when the main-thread menu pick wins over the GPU scene pick
        bool menuWin = false;
        float menuHitPoint[3] = {0.f, 0.f, 0.f};

        // GPU pick: orthographic camera attached to the right-hand ray; the center
        // pixel of the id buffer lies exactly on the ray
        {
            float o[3], d[3], len;
            {
                std::lock_guard<std::mutex> lock(batchMutex);
                memcpy(o, rayOrigin[1], sizeof(o));
                memcpy(d, rayDir[1], sizeof(d));
                len = rayLen[1];
            }
            // line-vs-face priority eps along the ray, and lateral pick tolerance,
            // both in meters (scene units)
            constexpr float kLinePickEpsMeters = 10.f / 1000.f;  // eps = 10 mm along the ray
            constexpr float kLinePickTolMeters = 10.f / 1000.f;  // lateral tolerance = 10 mm
            const float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            const bool helperTris = helperGpuUploaded &&
                (helperLocal.vertexCount + helperLocal.tvertexCount) > 0;
            if (len <= 0.f) {
                // trigger released: no pick
                curPickId = 0;
                curPickPoint[0] = curPickPoint[1] = curPickPoint[2] = 0.f;
                curPickNormal[0] = curPickNormal[1] = curPickNormal[2] = 0.f;
                curPickDist = 0.f;
            }
            // on huge models the pick is expensive (full-scene draw into the id buffer
            // plus a CPU scan over all line segments), so recompute it only when the
            // ray moved, the geometry changed, or every 3rd frame; otherwise the
            // previous result is reused and costs nothing
            const bool rayMoved = memcmp(o, prevPickRayO, sizeof(o)) != 0 ||
                                  memcmp(d, prevPickRayD, sizeof(d)) != 0;
            const bool doPick = len > 0.f && dl > 1e-6f && (local.vertexCount > 0 || helperTris) &&
                                (rayMoved || geomNew || frameNo % 3 == 0);
            if (doPick) {
                memcpy(prevPickRayO, o, sizeof(o));
                memcpy(prevPickRayD, d, sizeof(d));
                const float inv = 1.f / dl;
                const float dn[3] = {d[0] * inv, d[1] * inv, d[2] * inv};
                float vp[16];
                lookAtVP(o, dn, 0.05f, 0.0f, len, vp);
                gl.glDisable(GL_SCISSOR_TEST);
                gl.glEnable(GL_DEPTH_TEST);
                gl.glUseProgram(idProg);
                gl.glUniformMatrix4fv(idUViewProj, 1, GL_FALSE, vp);
                gl.glUniformMatrix4fv(idUWorld, 1, GL_FALSE, wmDraw);
                // face pass: triangles into the id buffer, center pixel = the ray
                GLuint faceId = 0;
                float faceDepth = 1.f;
                gl.glBindFramebuffer(GL_FRAMEBUFFER, idFbo);
                gl.glViewport(0, 0, idSize, idSize);
                gl.glClearColor(0.f, 0.f, 0.f, 0.f);
                gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                gl.glBindVertexArray(vao);
                gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(local.vertexCount));
                gl.glBindVertexArray(vaoT);
                gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(local.tvertexCount));
                gl.glBindVertexArray(0);
                // stage-space helpers (working plane, preview lines) sit at identity
                // world, so the right-hand ray also clips at the working plane
                if (helperTris) {
                    float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                    gl.glUniformMatrix4fv(idUWorld, 1, GL_FALSE, ident);
                    gl.glBindVertexArray(vaoHelper);
                    gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(helperLocal.vertexCount + helperLocal.tvertexCount));
                    gl.glBindVertexArray(0);
                    gl.glUniformMatrix4fv(idUWorld, 1, GL_FALSE, wmDraw);
                }
                gl.glReadPixels(idSize / 2, idSize / 2, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &faceId);
                gl.glReadPixels(idSize / 2, idSize / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &faceDepth);
                gl.glUseProgram(0);
                gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                // ortho with zn=0, zf=len: view-space distance = len * depth
                const float faceDist = len * faceDepth;
                // line pick on the CPU: exact ray-to-segment distance over the extracted
                // line segments (world-transformed by uWorld), lateral tolerance in meters
                GLuint lineId = 0;
                float lineDist = 1e30f;
                float linePoint[3] = {};  // closest point on the winning segment (stage space)
                // exact ray-to-segment distance; m transforms the segment endpoints
                // into stage space (wm for the scene, identity for the helpers)
                auto scanLines = [&](const std::vector<float>& lv, const std::vector<uint32_t>& li,
                                     size_t count, const float* m) {
                    for (size_t k = 0; k + 1 < count; k += 2) {
                        const float* A = &lv[k * 10];
                        const float* B = &lv[(k + 1) * 10];
                        float ax = m[0]*A[0] + m[4]*A[1] + m[8]*A[2] + m[12];
                        float ay = m[1]*A[0] + m[5]*A[1] + m[9]*A[2] + m[13];
                        float az = m[2]*A[0] + m[6]*A[1] + m[10]*A[2] + m[14];
                        float bx = m[0]*B[0] + m[4]*B[1] + m[8]*B[2] + m[12];
                        float by = m[1]*B[0] + m[5]*B[1] + m[9]*B[2] + m[13];
                        float bz = m[2]*B[0] + m[6]*B[1] + m[10]*B[2] + m[14];
                        const float ux = bx - ax, uy = by - ay, uz = bz - az;
                        const float wx = o[0] - ax, wy = o[1] - ay, wz = o[2] - az;
                        const float b = dn[0]*ux + dn[1]*uy + dn[2]*uz;
                        const float c = ux*ux + uy*uy + uz*uz;
                        const float dd = dn[0]*wx + dn[1]*wy + dn[2]*wz;
                        const float e = ux*wx + uy*wy + uz*wz;
                        const float den = c - b * b;  // a = |d|^2 = 1
                        float s = den > 1e-9f ? (e - b * dd) / den : 0.f;
                        s = s < 0.f ? 0.f : (s > 1.f ? 1.f : s);
                        float t = b * s - dd;
                        if (t < 0.f) {
                            continue;  // behind the controller
                        }
                        const float px = o[0] + t * dn[0] - (ax + s * ux);
                        const float py = o[1] + t * dn[1] - (ay + s * uy);
                        const float pz = o[2] + t * dn[2] - (az + s * uz);
                        const float dist = sqrtf(px*px + py*py + pz*pz);
                        if (dist <= kLinePickTolMeters && t < lineDist) {
                            lineDist = t;
                            lineId = li[k];
                            linePoint[0] = ax + s * ux;
                            linePoint[1] = ay + s * uy;
                            linePoint[2] = az + s * uz;
                        }
                    }
                };
                if (local.lineVertexCount > 0)
                    scanLines(local.lineVerts, local.lineIds, local.lineVertexCount, wmDraw);
                if (helperGpuUploaded && helperLocal.lineVertexCount > 0) {
                    float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                    scanLines(helperLocal.lineVerts, helperLocal.lineIds, helperLocal.lineVertexCount, ident);
                }
                GLuint rid = 0;
                float dist = 0.f;
                bool lineWon = false;
                // depth eps scales with the obliquity of the ray to the face: a lateral
                // miss of tol corresponds to a larger depth difference on grazing rays
                float depthEps = kLinePickEpsMeters;
                if (faceId != 0) {
                    auto fit = idNormalsLocal.find(faceId);
                    if (fit != idNormalsLocal.end()) {
                        const float* n = fit->second.data();
                        // rotate into stage space by the draw matrix and renormalize
                        // (the scale correction would otherwise skew cosA by k)
                        float nx = wmDraw[0]*n[0] + wmDraw[4]*n[1] + wmDraw[8]*n[2];
                        float ny = wmDraw[1]*n[0] + wmDraw[5]*n[1] + wmDraw[9]*n[2];
                        float nz = wmDraw[2]*n[0] + wmDraw[6]*n[1] + wmDraw[10]*n[2];
                        const float nl = sqrtf(nx*nx + ny*ny + nz*nz);
                        if (nl > 1e-20f) { nx /= nl; ny /= nl; nz /= nl; }
                        const float cosA = fabsf(dn[0]*nx + dn[1]*ny + dn[2]*nz);
                        depthEps = kLinePickTolMeters / (cosA > 0.15f ? cosA : 0.15f);
                    }
                }
                if (lineId != 0 && (faceId == 0 || lineDist <= faceDist + depthEps)) {
                    rid = lineId;   // line has priority
                    dist = lineDist;
                    lineWon = true;
                }
                else if (faceId != 0 && faceDepth < 1.f) {
                    rid = faceId;
                    dist = faceDist;
                }
                if (rid != 0) {
                    curPickId = rid;
                    curPickDist = dist;
                    if (lineWon) {
                        // the marker and the ray end stay on the line itself
                        curPickPoint[0] = linePoint[0];
                        curPickPoint[1] = linePoint[1];
                        curPickPoint[2] = linePoint[2];
                    }
                    else {
                        curPickPoint[0] = o[0] + d[0] / dl * dist;
                        curPickPoint[1] = o[1] + d[1] / dl * dist;
                        curPickPoint[2] = o[2] + d[2] / dl * dist;
                    }
                    // face normal of the picked group (scene space), rotated by the
                    // current world transform into stage space; renormalized so the
                    // scale correction does not change its length (SoRayPickAction
                    // reports unit normals)
                    auto nit = idNormalsLocal.find(rid);
                    if (nit != idNormalsLocal.end()) {
                        const float* n = nit->second.data();
                        float nx = wmDraw[0] * n[0] + wmDraw[4] * n[1] + wmDraw[8] * n[2];
                        float ny = wmDraw[1] * n[0] + wmDraw[5] * n[1] + wmDraw[9] * n[2];
                        float nz = wmDraw[2] * n[0] + wmDraw[6] * n[1] + wmDraw[10] * n[2];
                        const float nl = sqrtf(nx*nx + ny*ny + nz*nz);
                        if (nl > 1e-20f) { nx /= nl; ny /= nl; nz /= nl; }
                        curPickNormal[0] = nx;
                        curPickNormal[1] = ny;
                        curPickNormal[2] = nz;
                    }
                }
            }
            geomNew = false;
            {
                std::lock_guard<std::mutex> lock(batchMutex);
                // A main-thread menu pick (rayHit[1]) wins unconditionally for the
                // right hand while the trigger is held: the menu is a UI element
                // floating at the controller, so when the ray hits it, the ray clips
                // at the menu, the marker sits on it, the scene preselection
                // highlight is suppressed and the scene pick is reported as "no
                // hit". Without this, nearby scene edges (the line pick has a lateral
                // tolerance and priority over faces) would steal the ray before it
                // reaches the menu buttons.
                if (rayHitValid[1] && len > 0.f) {
                    menuWin = true;
                    menuHitPoint[0] = rayHit[1][0];
                    menuHitPoint[1] = rayHit[1][1];
                    menuHitPoint[2] = rayHit[1][2];
                }
                lastPickId = menuWin ? 0 : curPickId;
                memcpy(lastPickPoint, curPickPoint, sizeof(curPickPoint));
                memcpy(lastPickNormal, curPickNormal, sizeof(curPickNormal));
            }
            // the id pass clears with (0,0,0,0) and unbinds the program; restore both
            if (arMode.load())
                gl.glClearColor(0.f, 0.f, 0.f, 0.f);
            else
                gl.glClearColor(0.6f, 0.6f, 0.8f, 1.0f);
            gl.glUseProgram(prog);
            gl.glUniform1ui(uHighlightId, highlightEnabled.load() && !menuWin ? curPickId : 0u);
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
            // transparent triangles last: alpha blending, no depth write so
            // overlapping transparent faces do not occlude each other incorrectly
            if (local.tvertexCount > 0) {
                gl.glEnable(GL_BLEND);
                gl.glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                gl.glDepthMask(GL_FALSE);
                gl.glBindVertexArray(vaoT);
                gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(local.tvertexCount));
                gl.glBindVertexArray(0);
                gl.glDepthMask(GL_TRUE);
                gl.glDisable(GL_BLEND);
            }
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
                    bool visible;
                    float hit[3];
                    bool hitValid;
                    bool builderActive = false;
                    float builderPoint[3] = {};
                    {
                        std::lock_guard<std::mutex> lock(batchMutex);
                        memcpy(o, rayOrigin[h], sizeof(o));
                        memcpy(d, rayDir[h], sizeof(d));
                        len = rayLen[h];
                        visible = rayVisible[h];
                        memcpy(hit, rayHit[h], sizeof(hit));
                        hitValid = rayHitValid[h];
                        if (h == 1) {
                            builderActive = builderRayActive;
                            memcpy(builderPoint, builderRayPoint, sizeof(builderPoint));
                        }
                    }
                    // builder-mode override (right hand): Python owns the ray -- it
                    // stays visible regardless of the trigger and clips at the
                    // placement point, which can be a snap point the GPU pick
                    // cannot see (SoPointSet preview vertices)
                    if (h == 1 && builderActive) {
                        if (len <= 0.f) {
                            len = 10.0f;
                        }
                        visible = true;
                    }
                    if (len <= 0.f || !visible) {
                        if (h == 1) {
                            std::lock_guard<std::mutex> lock(batchMutex);
                            lastRayVisible = false;
                            lastRayClipped = false;
                        }
                        continue;
                    }
                    // the ray is clipped at the intersection point: for the right hand
                    // a menu hit (rayHit, menuWin) wins, then the builder-mode
                    // placement point, then the GPU scene pick; on a line hit the ray
                    // ends on the line itself
                    float ex, ey, ez;
                    bool clipped = false;
                    if (h == 1 && menuWin) {
                        ex = menuHitPoint[0];
                        ey = menuHitPoint[1];
                        ez = menuHitPoint[2];
                        clipped = true;
                    }
                    else if (h == 1 && builderActive) {
                        ex = builderPoint[0];
                        ey = builderPoint[1];
                        ez = builderPoint[2];
                        clipped = true;
                    }
                    else if (h == 1 && curPickId != 0) {
                        ex = curPickPoint[0];
                        ey = curPickPoint[1];
                        ez = curPickPoint[2];
                        clipped = true;
                    }
                    else if (hitValid) {
                        ex = hit[0];
                        ey = hit[1];
                        ez = hit[2];
                        clipped = true;
                    }
                    else {
                        ex = o[0] + d[0] * len;
                        ey = o[1] + d[1] * len;
                        ez = o[2] + d[2] * len;
                    }
                    // hand 0 cyan, hand 1 yellow; zero normal -> unlit in the shader
                    const float col[2][3] = {{0.2f, 0.7f, 1.0f}, {1.0f, 0.85f, 0.2f}};
                    float rv[2 * 10] = {
                        o[0], o[1], o[2], 0, 0, 0, col[h][0], col[h][1], col[h][2], 1.0f,
                        ex, ey, ez,
                        0, 0, 0, col[h][0], col[h][1], col[h][2], 1.0f
                    };
                    const uint32_t rid[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayAttrs);
                    gl.glBufferData(GL_ARRAY_BUFFER, sizeof(rv), rv, GL_DYNAMIC_DRAW);
                    gl.glBindBuffer(GL_ARRAY_BUFFER, vboRayIds);
                    gl.glBufferData(GL_ARRAY_BUFFER, sizeof(rid), rid, GL_DYNAMIC_DRAW);
                    gl.glBindVertexArray(vaoRay);
                    gl.glDrawArrays(GL_LINES, 0, 2);
                    gl.glBindVertexArray(0);
                    if (clipped) {
                        float tm[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, ex, ey, ez, 1};
                        gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, tm);
                        gl.glBindVertexArray(vaoMarker);
                        gl.glDrawArrays(GL_TRIANGLES, 0, markerVertCount);
                        gl.glBindVertexArray(0);
                        gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, ident);
                    }
                    if (h == 1) {
                        // diagnostic readback for Gui.VR.rayState()
                        std::lock_guard<std::mutex> lock(batchMutex);
                        lastRayVisible = true;
                        lastRayClipped = clipped;
                        lastRayEnd[0] = ex;
                        lastRayEnd[1] = ey;
                        lastRayEnd[2] = ez;
                    }
                }
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wmDraw);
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
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wmDraw);
            }
            // VR menus: posed quads in stage space, drawn last and unculled
            // (menu widgets are single-sided quads)
            if (menuGpuUploaded) {
                for (size_t mi = 0; mi < menuLocal.size() && mi < 4; mi++) {
                    bool vis;
                    float pm[16];
                    {
                        std::lock_guard<std::mutex> lock(batchMutex);
                        vis = menuVisible[mi];
                        memcpy(pm, menuPoseM[mi], sizeof(pm));
                    }
                    const Batch& mb = menuLocal[mi];
                    const size_t totalVerts = mb.vertexCount + mb.tvertexCount;
                    if (!vis || totalVerts == 0)
                        continue;
                    gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, pm);
                    gl.glBindVertexArray(vaoMenu[mi]);
                    gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(totalVerts));
                    gl.glBindVertexArray(0);
                    if (mb.lineVertexCount > 0) {
                        gl.glBindVertexArray(vaoMenuLines[mi]);
                        gl.glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(mb.lineVertexCount));
                        gl.glBindVertexArray(0);
                    }
                    gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wmDraw);
                }
            }
            // stage-space helpers (working plane, line preview): identity world,
            // transparent faces (the working plane) drawn blended after the opaque
            if (helperGpuUploaded && (helperLocal.vertexCount + helperLocal.tvertexCount) > 0) {
                float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, ident);
                gl.glBindVertexArray(vaoHelper);
                if (helperLocal.vertexCount > 0)
                    gl.glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(helperLocal.vertexCount));
                if (helperLocal.tvertexCount > 0) {
                    gl.glEnable(GL_BLEND);
                    gl.glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    gl.glDepthMask(GL_FALSE);
                    gl.glDrawArrays(GL_TRIANGLES, static_cast<GLsizei>(helperLocal.vertexCount),
                                   static_cast<GLsizei>(helperLocal.tvertexCount));
                    gl.glDepthMask(GL_TRUE);
                    gl.glDisable(GL_BLEND);
                }
                gl.glBindVertexArray(0);
                if (helperLocal.lineVertexCount > 0) {
                    gl.glBindVertexArray(vaoHelperLines);
                    gl.glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(helperLocal.lineVertexCount));
                    gl.glBindVertexArray(0);
                }
                gl.glUniformMatrix4fv(uWorld, 1, GL_FALSE, wmDraw);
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
    gl.glDeleteBuffers(1, &vboHelperAttrs);
    gl.glDeleteBuffers(1, &vboHelperIds);
    gl.glDeleteVertexArrays(1, &vaoHelper);
    gl.glDeleteBuffers(1, &vboHelperLineAttrs);
    gl.glDeleteBuffers(1, &vboHelperLineIds);
    gl.glDeleteVertexArrays(1, &vaoHelperLines);
    gl.glDeleteBuffers(1, &vboMarkerAttrs);
    gl.glDeleteBuffers(1, &vboMarkerIds);
    gl.glDeleteVertexArrays(1, &vaoMarker);
    gl.glDeleteFramebuffers(1, &idFbo);
    gl.glDeleteRenderbuffers(1, &idDepth);
    gl.glDeleteTextures(1, &idTex);
    gl.glDeleteProgram(idProg);
    gl.glDeleteProgram(prog);
    ctx.doneCurrent();
}
