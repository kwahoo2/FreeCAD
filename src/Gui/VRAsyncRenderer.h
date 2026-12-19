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
#include <array>
#include <atomic>
#include <condition_variable>

// Note: SoFCSelectionRoot's per-action stack map is guarded internally
// (ActionStacksMutex in SoFCUnifiedSelection.cpp, commit 865c6856d5), and the
// extractor thread only ever runs SoCallbackAction traversals, which dispatch
// to callback() virtuals and never touch the selection roots' contextMap /
// SelStack (those are only reached from doAction/rayPick/GLRender on the main
// thread). The coarse g_vrSceneActionMutex that used to serialize all scene
// actions was removed: it made the GUI thread stall for whole-leaf extraction
// times (~1 s) whenever a re-extraction ran concurrently with main-thread
// raycasts or live edit drawing.
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class SoNode;
class SoPath;
class SoCallbackAction;
class QOpenGLContext;

class VRAsyncRenderer : public QThread
{
public:
    VRAsyncRenderer();
    ~VRAsyncRenderer() override;

    void setShareContext(QOpenGLContext* ctx);
    void setScene(SoNode* root, const SbViewportRegion& vp);
    // colorTex and depthTex are textures created on the XR (main) context; textures
    // are shared across contexts of a share group, so the worker renders into them
    // and the main thread can depth-test its own geometry (edit mode) against the
    // worker's depth
    void setTarget(unsigned colorTex, unsigned depthTex, int w, int h);
    void setEyeViewProj(int eye, const float m[16]);
    void setWorldMatrix(const float m[16]);   // per-frame world transform (locomotion)
    // worker-side model scale: the extraction bakes the workplace SoScale value
    // into the vertices, so a scale change would otherwise need a full
    // re-extraction (a visible freeze on huge models). Instead the worker applies
    // current/baked as a draw-time correction on uWorld, which makes slider moves
    // instant. setPendingBakedScale() must be called before every startExtraction()
    // with the scale that generation will bake; the worker adopts it as the baked
    // scale when the generation is swapped in.
    void setCurrentModelScale(float s) { currentModelScale.store(s); }
    void setPendingBakedScale(float s) { pendingBakedScale.store(s); }
    // AR passthrough: clear to transparent black instead of the opaque VR
    // background so the camera image shows through (additive: black adds
    // nothing; alpha blend: background alpha stays 0)
    void setARMode(bool on) { arMode.store(on); }
    // true while the extractor thread is still pulling leaves (covers the
    // progressive first load, which sceneBusy() does not -- it only tracks the
    // double-buffered re-extractions)
    bool extracting() { std::lock_guard<std::mutex> lock(extractMutex); return !extractFinished; }
    // selection ray for a hand, in stage space (drawn with identity world);
    // length <= 0 disables picking for that hand
    void setRay(int hand, const float origin[3], const float dir[3], float length);
    // visibility of the drawn ray only (picking still uses the full ray length)
    void setRayVisible(int hand, bool visible);
    // main-thread pick result on the GUI helpers (menus): the worker clips the
    // ray at this point and draws the hit sphere there; for the right hand a
    // menu hit wins over the GPU scene pick while the trigger is held
    void setRayHit(int hand, const float point[3], bool valid);
    // builder-mode ray override for the right hand: Python (Mod/VR line builder)
    // owns the ray -- it stays visible regardless of the trigger and clips at the
    // given placement point, which can be a snap point the GPU pick cannot see
    // (e.g. the SoPointSet preview vertices). Cleared with valid=false.
    void setBuilderRay(const float point[3], bool valid);
    // diagnostic readback of the right-hand ray as last drawn by the worker
    void getRayState(bool* visible, bool* clipped, float end[3]);
    // controller model (Inventor .iv) extracted once, drawn per hand at ctrlPose;
    // pose is a stage-space matrix, column-major
    bool loadControllerModel(const char* path);
    void setControllerPose(int hand, const float m[16]);
    // latest GPU-side pick: an orthographic camera attached to the right-hand ray
    // renders object ids into an id buffer; the center pixel gives id + depth + normal.
    // Returns false when the ray hit nothing. Point/normal are in stage space.
    bool getLastPick(uint32_t* id, float point[3], float normal[3] = nullptr);
    // resolves a picked path to a label (e.g. the document object name, the same
    // object SoRayPickAction-based code reports via the picked path)
    using PathLabelResolver = std::function<std::string(const SoPath*)>;
    void setPathLabelResolver(PathLabelResolver r) { labelResolver = std::move(r); }
    // label of a primitive-group id, computed at extraction time; empty if unknown
    std::string labelForId(uint32_t id);
    // face/line index of a primitive-group id (like SoFaceDetail/SoLineDetail
    // partIndex); isLine tells whether the group came from a line shape
    long long partForId(uint32_t id, bool* isLine = nullptr);

    // producer side, progressive: startExtraction() queues the scene's geometry
    // leaves (shape/line nodes, as SoPaths from the scene root so ids keep
    // resolving), grouped by their top-level object and ordered nearest-to-headPos
    // first; a dedicated extractor thread then pulls leaves off the queue and
    // publishes each as a chunk the worker appends to the GPU buffers and renders
    // immediately, so the GUI thread never blocks on scene traversal
    void startExtraction(SoNode* root, const float headPos[3], bool reset = false);
    // document scene changed while VR is active (builders, drag): re-extract the
    // whole scene on the next frame (throttled by the caller)
    void sceneContentChanged() { std::lock_guard<std::mutex> lock(extractMutex); sceneDirty = true; }
    bool sceneDirtyFlag() { std::lock_guard<std::mutex> lock(extractMutex); return sceneDirty; }
    // subtrees excluded from extraction while they are edited live (edit mode):
    // the main thread renders them from the Coin tree every frame and they are
    // re-extracted into the static batch when the edit ends. Only read while the
    // extraction queue is built (main thread), so no locking is needed
    void setSkipSubtrees(const std::vector<SoNode*>& nodes) { skipSubtrees = nodes; }
    // true while a re-extraction is still accumulating its shadow batch; callers
    // should not start a new re-extraction then (the dirty flag stays set and the
    // extraction is retried after the swap)
    bool sceneBusy() { std::lock_guard<std::mutex> lock(batchMutex); return shadowActive && !shadowReady; }
    // generation currently displayed by the worker (swapped in) and generation
    // most recently started by startExtraction(); used by CoinXRWidget to retire
    // live edit drawing exactly when the re-extraction that returns the edited
    // objects to the static batch swaps in
    uint64_t renderedGeneration() { std::lock_guard<std::mutex> lock(batchMutex); return renderedGen; }
    uint64_t currentExtractGeneration() { std::lock_guard<std::mutex> lock(extractMutex); return extractGen; }
    // preselection highlight (picked-id edge highlight); disabled while a builder
    // mode is active, where the ray is used for placement, not selection
    void setHighlightEnabled(bool e) { highlightEnabled = e; }
    std::atomic<bool> highlightEnabled {true};
    bool extractionDone();

    // VR menus: named scenegraphs under the GUI root are rendered by the worker as
    // separate batches with a per-frame pose (stage space) and visibility; the
    // Python side calls menuContentChanged() when widget colors/text change and the
    // main thread re-extracts them on the next extractMenusIfDirty()
    int addMenuScene(SoNode* node);   // returns the menu index
    bool hasMenuScene(SoNode* node);
    void menuContentChanged() { std::lock_guard<std::mutex> lock(menuMutex); menuDirty = true; }
    bool extractMenusIfDirty();        // main thread, per frame
    void setMenuPose(int index, const float m[16]);
    void setMenuVisible(int index, bool visible);
    // stage-space helper geometry (vrPickSep: working plane, line preview, labels),
    // drawn by the worker with identity world; re-extracted every frame because the
    // Python side mutates it continuously (switch visibility is respected)
    void setHelperScene(SoNode* node) { helperScene = node; }
    void extractHelpers();              // main thread, per frame
    // render the already-published batch again (no re-extraction)
    void renderPublished() { go.release(); }
    // main thread waits until the worker finished rendering the published batch
    bool waitDone();
    void stop();

    // number of extracted triangles/line vertices in the current batch (for tests)
    long currentTriangleCount();
    long currentLineVertexCount();

    // one queued geometry leaf: an SoPath from the scene root plus the Coin
    // state nodes (material/binding/base color) that precede it in traversal order
    struct ExtractUnit {
        SoPath* path = nullptr;  // owned (ref'd)
        const SoNode* mat = nullptr;
        const SoNode* matBinding = nullptr;
        const SoNode* baseColor = nullptr;
        float rank = 0.f;
        uint64_t gen = 0;        // extraction generation this unit belongs to
        ~ExtractUnit() { if (path) path->unref(); }
    };

protected:
    void run() override;

private:
    struct Batch;
    // stable id for a primitive group (face/edge) of a scene node; part is the
    // face/line index derived from the shape's partIndex/coordIndex fields
    uint32_t primitiveId(const SoPath* path, long long part, bool isLine,
                         const float* faceNormal = nullptr);
    struct ExtractCbCtx;
    void setupExtractCallbacks(SoCallbackAction& action, ExtractCbCtx& ctx);
    void extractBatch(SoNode* root, Batch& batch);   // whole-subtree extraction
    // single-leaf extraction via path; mat/matBinding/baseColor are the Coin
    // state nodes seen before the leaf in traversal order (sibling state)
    void extractBatchPath(SoPath* path, const SoNode* mat, const SoNode* matBinding,
                          const SoNode* baseColor, Batch& batch);

    struct Batch {
        // vertex layout: pos3 + normal3 + color4 (rgba) = 10 floats, scene space
        std::vector<float> verts;     // opaque triangle vertices
        std::vector<uint32_t> ids;    // per-vertex object id
        size_t vertexCount = 0;
        std::vector<float> tverts;    // transparent triangle vertices (alpha < 1)
        std::vector<uint32_t> tids;
        size_t tvertexCount = 0;
        std::vector<float> lineVerts; // pos3 + normal3(unused) + color4 per line vertex
        std::vector<uint32_t> lineIds;
        size_t lineVertexCount = 0;
    };

    QOpenGLContext* shareCtx = nullptr;
    SoNode* scene = nullptr;
    SbViewportRegion vpReg;
    unsigned colorTex = 0;   // shared texture used as the worker's color target
    unsigned depthTex = 0;    // shared depth-stencil texture (main thread depth-tests against it)
    int width = 0, height = 0;
    float eyeViewProj[2][16] = {};
    float worldM[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    // model-scale tracking for the draw-time correction (see setCurrentModelScale)
    std::atomic<float> currentModelScale {0.001f};   // scale the user currently sees
    std::atomic<float> bakedModelScale {0.001f};     // scale of the displayed batch
    std::atomic<float> pendingBakedScale {0.001f};   // scale the in-flight generation bakes
    std::atomic<bool> arMode {false};                // AR passthrough background
    float rayOrigin[2][3] = {};
    float rayDir[2][3] = {};
    float rayLen[2] = {0.f, 0.f};
    bool rayVisible[2] = {false, false};
    float rayHit[2][3] = {};
    bool rayHitValid[2] = {false, false};
    // builder-mode ray override (right hand, driven from Python)
    bool builderRayActive = false;
    float builderRayPoint[3] = {};
    // diagnostic readback of the right-hand ray as last drawn by the worker
    bool lastRayVisible = false;
    bool lastRayClipped = false;
    float lastRayEnd[3] = {};
    float ctrlPose[2][16] = {
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}
    };
    SoNode* ctrlScene = nullptr;
    Batch ctrlBatch;
    bool hasCtrlBatch = false;
    uint32_t lastPickId = 0;
    float lastPickPoint[3] = {};
    float lastPickNormal[3] = {};

    std::mutex batchMutex;
    std::vector<std::pair<uint64_t, Batch>> pendingChunks;  // (generation, chunk)
    bool hasPending = false;
    // re-extraction double buffer: while shadowActive, the worker keeps rendering
    // the old batch (renderedGen) and accumulates the new generation separately;
    // when the new extraction finishes the batches swap atomically (no flicker)
    bool shadowActive = false;
    bool shadowReady = false;
    uint64_t shadowGen = 0;
    uint64_t renderedGen = 0;
    long currentTris = 0;
    long currentLineVerts = 0;

    // extractor thread state; the scene is only read here (the document is not
    // modified while the VR view is active), so traversal off the GUI thread is safe
    std::mutex extractMutex;
    std::condition_variable extractCv;
    std::thread extractor;
    bool extractStop = false;
    std::vector<ExtractUnit> extractQueue;
    size_t extractIdx = 0;
    bool extractFinished = true;
    uint64_t extractGen = 0;     // bumped on every startExtraction, tags queued units
    bool sceneDirty = false;     // set via sceneContentChanged(), consumed by the caller
    std::vector<SoNode*> skipSubtrees;  // edit-mode subtrees excluded from extraction
    void extractorLoop();

    // VR menu batches: one per registered menu scenegraph
    std::mutex menuMutex;
    std::vector<SoNode*> menuScenes;
    bool menuDirty = true;
    std::vector<Batch> pendingMenuChunks;  // under batchMutex, replaces on re-extract
    bool hasMenuBatch = false;
    float menuPoseM[4][16] = {};
    bool menuVisible[4] = {};
    // stage-space helpers (working plane etc.), re-extracted per frame
    SoNode* helperScene = nullptr;
    Batch pendingHelpers;             // under batchMutex, replaces on re-extract
    bool hasHelpers = false;
    bool helpersWereEmpty = true;     // under batchMutex: skip no-op helper uploads

    std::mutex idMutex;
    std::thread::id mainThreadId;  // label resolution uses GUI APIs, main thread only
    std::unordered_map<const SoNode*, std::unordered_map<long long, uint32_t>> idRegistry;
    std::unordered_map<const SoNode*, std::string> leafLabels;  // leaf shape -> label, resolved on the main thread
    std::unordered_map<uint32_t, std::string> idLabels;  // id -> object label from the path
    std::unordered_map<uint32_t, std::pair<long long, bool>> idPartInfo;  // id -> (part, isLine)
    std::unordered_map<uint32_t, std::array<float, 3>> idNormals;  // id -> scene-space face normal
    PathLabelResolver labelResolver;
    size_t totalIds = 0;

    QSemaphore go {0};
    QSemaphore done {0};
    QSemaphore ready {0};
    volatile bool quitFlag = false;
    bool asyncDebug = true;
};
