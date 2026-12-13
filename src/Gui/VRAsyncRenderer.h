#pragma once

// async-render PoC: the main thread extracts triangle soup from the Coin scene
// graph (SoCallbackAction) into immutable CPU buffers; this worker thread uploads
// the latest batch to a VBO on a GL context shared with the XR context and draws
// both eyes with a minimal shader into the shared color texture. The worker
// never touches the scene graph, so there is no cross-thread scene access.
// The scene is extracted WITHOUT the world transform node (it is a sibling of the
// scene root), so extracted vertices are in scene space and the world transform
// (locomotion) is applied per frame as the uWorld shader uniform.

#include <QThread>
#include <QSemaphore>
#include <Inventor/SbViewportRegion.h>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

class SoNode;
class QOpenGLContext;

class VRAsyncRenderer : public QThread
{
public:
    VRAsyncRenderer();
    ~VRAsyncRenderer() override;

    void setShareContext(QOpenGLContext* ctx);
    void setScene(SoNode* root, const SbViewportRegion& vp);
    void setTarget(unsigned colorTex, int w, int h);
    void setEyeViewProj(int eye, const float m[16]);
    void setWorldMatrix(const float m[16]);   // per-frame world transform (locomotion)
    // selection ray for a hand, in stage space (drawn with identity world);
    // length <= 0 hides the ray
    void setRay(int hand, const float origin[3], const float dir[3], float length);
    // controller model (Inventor .iv) extracted once, drawn per hand at ctrlPose;
    // pose is a stage-space matrix, column-major
    bool loadControllerModel(const char* path);
    void setControllerPose(int hand, const float m[16]);
    // latest GPU-side pick: an orthographic camera attached to the right-hand ray
    // renders object ids into an id buffer; the center pixel gives id + depth.
    // Returns false when the ray hit nothing. Point is in stage space.
    bool getLastPick(uint32_t* id, float point[3]);

    // producer side (main thread): extract the scene and publish the batch
    void extractAndPublish();
    // render the already-published batch again (no re-extraction)
    void renderPublished() { go.release(); }
    // main thread waits until the worker finished rendering the published batch
    bool waitDone();
    void stop();

    // number of extracted triangles/line vertices in the current batch (for tests)
    long currentTriangleCount();
    long currentLineVertexCount();

protected:
    void run() override;

private:
    struct Batch;
    // stable id for a primitive group (face/edge) of a scene node; part is the
    // face/line index derived from the shape's partIndex/coordIndex fields
    uint32_t primitiveId(const SoNode* node, long long part);
    void extractBatch(SoNode* root, Batch& batch);

    struct Batch {
        std::vector<float> verts;     // pos3 + normal3 + color3 per triangle vertex (scene space)
        std::vector<uint32_t> ids;    // per-vertex object id
        size_t vertexCount = 0;
        std::vector<float> lineVerts; // pos3 + normal3(unused) + color3 per line vertex (scene space)
        std::vector<uint32_t> lineIds;
        size_t lineVertexCount = 0;
    };

    QOpenGLContext* shareCtx = nullptr;
    SoNode* scene = nullptr;
    SbViewportRegion vpReg;
    unsigned colorTex = 0;   // shared texture used as the worker's color target
    int width = 0, height = 0;
    float eyeViewProj[2][16] = {};
    float worldM[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float rayOrigin[2][3] = {};
    float rayDir[2][3] = {};
    float rayLen[2] = {0.f, 0.f};
    float ctrlPose[2][16] = {
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}
    };
    SoNode* ctrlScene = nullptr;
    Batch ctrlBatch;
    bool hasCtrlBatch = false;
    uint32_t lastPickId = 0;
    float lastPickPoint[3] = {};

    std::mutex batchMutex;
    Batch pending;
    bool hasPending = false;
    Batch current;
    bool hasCurrent = false;
    long currentTris = 0;
    long currentLineVerts = 0;

    std::mutex idMutex;
    std::unordered_map<const SoNode*, std::unordered_map<long long, uint32_t>> idRegistry;
    size_t totalIds = 0;

    QSemaphore go {0};
    QSemaphore done {0};
    QSemaphore ready {0};
    volatile bool quitFlag = false;
    bool asyncDebug = true;
};
