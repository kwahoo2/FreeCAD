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
    uint32_t objectIdForPath(const SoPath* path);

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

    std::mutex batchMutex;
    Batch pending;
    bool hasPending = false;
    Batch current;
    bool hasCurrent = false;
    long currentTris = 0;
    long currentLineVerts = 0;

    std::mutex idMutex;
    std::unordered_map<const SoNode*, uint32_t> idRegistry;

    QSemaphore go {0};
    QSemaphore done {0};
    QSemaphore ready {0};
    volatile bool quitFlag = false;
    bool asyncDebug = true;
};
