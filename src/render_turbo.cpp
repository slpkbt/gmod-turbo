#include "process_storage.h"
#include "config.h"
#include "frame_profile.h"
#include "prop_commands.h"

#include <atomic>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cctype>
#include <immintrin.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// GModTurbo scene accelerators (opt-in outside Quality):
//   1. Adaptive C_BaseAnimating::SetupBones Distance Cache (IClientRenderable vt[16])
//   2. Optional half-rate RTT shadows in Custom (CClientShadowMgr::ComputeShadowTextures vt[27])
//   3. Conservative BSP worldspawn Software Hi-Z Occlusion Culler (DrawModel vt[10])
// All vtables discovered dynamically via RTTI & Source CreateInterface (zero hardcoded RVAs!).
// ---------------------------------------------------------------------------

namespace {

struct Vec3 {
    float x, y, z;
};

struct Matrix3x4 {
    float m[3][4];
};

struct VMatrix {
    float m[4][4];
};

// Invalid or numerically unstable views must never reach integer raster
// coordinates. Unsupported projections fall back to the native draw path.
static bool ValidProjection(const VMatrix& matrix) {
    for (const auto& row : matrix.m)
        for (float v : row)
            if (!(std::abs(v)<=1.0e8f)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// RTTI VTable Discovery (supports primary voff=0 and secondary MI vtables!)
// ---------------------------------------------------------------------------
static void** FindRttiVTableWithOffset(HMODULE hMod, const char* rttiName, uint32_t expectedOffset) {
    if (!hMod || !rttiName) return nullptr;
    auto* base = reinterpret_cast<const uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    size_t imgSize = nt->OptionalHeader.SizeOfImage;
    size_t nameLen = std::strlen(rttiName);

    const uint8_t* tdNamePtr = nullptr;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !tdNamePtr; ++i, ++sec) {
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        if (sLen < nameLen + 1) continue;
        for (size_t off = 0; off + nameLen < sLen; ++off) {
            if (sStart[off] == '.' && sStart[off + 1] == '?' &&
                std::memcmp(sStart + off, rttiName, nameLen + 1) == 0) {
                tdNamePtr = sStart + off;
                break;
            }
        }
    }
    if (!tdNamePtr) return nullptr;

    uint32_t tdRva = static_cast<uint32_t>((tdNamePtr - base) - 16);
    uint32_t colPattern[4] = { 1u, expectedOffset, 0u, tdRva };
    const uint8_t* colPtr = nullptr;

    sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !colPtr; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 16 <= sLen; off += 4) {
            if (std::memcmp(sStart + off, colPattern, 16) == 0) {
                colPtr = sStart + off;
                break;
            }
        }
    }
    if (!colPtr) return nullptr;

    uintptr_t colVa = reinterpret_cast<uintptr_t>(colPtr);
    uintptr_t bVa   = reinterpret_cast<uintptr_t>(base);

    sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 16 <= sLen; off += 8) {
            uintptr_t v = *reinterpret_cast<const uintptr_t*>(sStart + off);
            if (v == colVa) {
                uintptr_t fn0 = *reinterpret_cast<const uintptr_t*>(sStart + off + 8);
                if (fn0 >= bVa && fn0 < bVa + imgSize) {
                    return reinterpret_cast<void**>(const_cast<uint8_t*>(sStart + off + 8));
                }
            }
        }
    }
    return nullptr;
}

// Replace EVERY .rdata vtable slot in module pointing to targetFn with hookFn
static int ReplaceAllRdataVTableRefs(HMODULE hMod, void* targetFn, void* hookFn) {
    if (!hMod || !targetFn || !hookFn || targetFn == hookFn) return 0;
    auto* base = reinterpret_cast<uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);

    int count = 0;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        if (std::memcmp(sec->Name, ".rdata", 6) != 0) continue;

        uint8_t* sStart = base + sec->VirtualAddress;
        size_t   sLen   = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 8 <= sLen; off += 8) {
            void** slot = reinterpret_cast<void**>(sStart + off);
            if (*slot == targetFn) {
                DWORD oldProt = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
                    *slot = hookFn;
                    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
                    ++count;
                }
            }
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// Source Engine Interfaces (verified on GMod x86-64!)
// ---------------------------------------------------------------------------
using FnCreateInterface       = void* (*)(const char* name, int* ret);
using FnEng_GetLocalPlayer    = int (*)(void* self);
using FnEng_IsInGame          = bool (*)(void* self);
using FnEng_WorldToScreen     = const VMatrix& (*)(void* self);
using FnEng_GetLevelName      = const char* (*)(void* self);
using FnEL_GetClientEntity    = void* (*)(void* self, int entnum);
using FnRend_GetRenderOrigin  = const Vec3& (*)(void* renderable);
using FnRend_GetRenderBounds  = void (*)(void* renderable, Vec3& mins, Vec3& maxs);

static void* g_pEngineClient = nullptr;
static void* g_pEntityList   = nullptr;
static void* g_pFileSystem   = nullptr;

static void AcquireInterfaces() {
    if (!g_pEngineClient) {
        HMODULE hEng = GetModuleHandleA("engine.dll");
        if (hEng) {
            auto ci = reinterpret_cast<FnCreateInterface>(GetProcAddress(hEng, "CreateInterface"));
            if (ci) {
                g_pEngineClient = ci("VEngineClient015", nullptr);
                if (!g_pEngineClient) g_pEngineClient = ci("VEngineClient013", nullptr);
            }
        }
    }
    if (!g_pEntityList) {
        HMODULE hCli = GetModuleHandleA("client.dll");
        if (hCli) {
            auto ci = reinterpret_cast<FnCreateInterface>(GetProcAddress(hCli, "CreateInterface"));
            if (ci) g_pEntityList = ci("VClientEntityList003", nullptr);
        }
    }
    if (!g_pFileSystem) {
        HMODULE hFs = GetModuleHandleA("filesystem_stdio.dll");
        if (hFs) {
            auto ci = reinterpret_cast<FnCreateInterface>(GetProcAddress(hFs, "CreateInterface"));
            if (ci) g_pFileSystem = ci("VFileSystem022", nullptr);
        }
    }
}

static inline bool EngIsInGame() {
    if (!g_pEngineClient) return false;
    void** vt = *reinterpret_cast<void***>(g_pEngineClient);
    return reinterpret_cast<FnEng_IsInGame>(vt[26])(g_pEngineClient);
}

static inline int EngGetLocalPlayerIdx() {
    if (!g_pEngineClient) return 0;
    void** vt = *reinterpret_cast<void***>(g_pEngineClient);
    return reinterpret_cast<FnEng_GetLocalPlayer>(vt[12])(g_pEngineClient);
}

static inline const VMatrix& EngWorldToScreen() {
    void** vt = *reinterpret_cast<void***>(g_pEngineClient);
    return reinterpret_cast<FnEng_WorldToScreen>(vt[36])(g_pEngineClient);
}

static inline const char* EngGetLevelName() {
    if (!g_pEngineClient) return "";
    void** vt = *reinterpret_cast<void***>(g_pEngineClient);
    const char* s = reinterpret_cast<FnEng_GetLevelName>(vt[51])(g_pEngineClient);
    return s ? s : "";
}

static inline void* GetLocalPlayerEntity() {
    if (!g_pEngineClient || !g_pEntityList) return nullptr;
    int idx = EngGetLocalPlayerIdx();
    if (idx <= 0) return nullptr;
    void** vt = *reinterpret_cast<void***>(g_pEntityList);
    return reinterpret_cast<FnEL_GetClientEntity>(vt[3])(g_pEntityList, idx);
}

static inline const Vec3& RenderableGetOrigin(void* renderable) {
    void** vt = *reinterpret_cast<void***>(renderable);
    return reinterpret_cast<FnRend_GetRenderOrigin>(vt[1])(renderable);
}

static inline void RenderableGetBounds(void* renderable, Vec3& mins, Vec3& maxs) {
    void** vt = *reinterpret_cast<void***>(renderable);
    reinterpret_cast<FnRend_GetRenderBounds>(vt[20])(renderable, mins, maxs);
}

// Per-frame camera state updated once per frame
static std::atomic<uint64_t> g_renderFrame{1};
static Vec3                  g_camOrigin{0.0f, 0.0f, 0.0f};
static std::atomic<void*>    g_localRenderable{nullptr};
static std::atomic<bool>     g_camValid{false};

// ---------------------------------------------------------------------------
// 0. v6.0 Hi-Z Visibility Feedback Table (links Hi-Z occlusion -> Bones/Anim/Interp/Think!)
//    Cleared immediately on the first visible frame in DrawModel -> 0 corner-peek pop!
// ---------------------------------------------------------------------------
// Scene snapshots, camera state and queued work all have a single owner.
// Source can call renderables from its own jobs. Forward those unmodified.
static std::atomic<bool> g_sceneReady{false};
static bool OptimizeScene(const TurboConfig& cfg) {
    return g_sceneReady.load(std::memory_order_acquire) && cfg.preset != TurboPreset::Quality &&
           GetCurrentThreadId() == frame::owner.load(std::memory_order_relaxed);
}

static constexpr size_t kVisTrackSlots = 2048; // power of 2
struct VisTrackSlot {
    std::atomic<void*>    rend{nullptr};
    std::atomic<uint64_t> culledFrame{0};
};
static VisTrackSlot g_visTrack[kVisTrackSlots];

static inline size_t VisHash(const void* p) {
    uintptr_t x = reinterpret_cast<uintptr_t>(p) >> 4;
    x ^= x >> 16;
    x *= 0x45d9f3bU;
    x ^= x >> 16;
    return static_cast<size_t>(x) & (kVisTrackSlots - 1);
}

static inline void MarkRenderableHiZCulled(void* rend, uint64_t curFrame) {
    VisTrackSlot& s = g_visTrack[VisHash(rend)];
    s.rend.store(rend, std::memory_order_relaxed);
    s.culledFrame.store(curFrame, std::memory_order_release);
}

static inline void ClearRenderableHiZCulled(void* rend) {
    VisTrackSlot& s = g_visTrack[VisHash(rend)];
    if (s.rend.load(std::memory_order_relaxed) == rend) {
        s.culledFrame.store(0, std::memory_order_relaxed);
    }
}

static inline bool WasRecentlyHiZCulled(void* rend, uint64_t curFrame) {
    const VisTrackSlot& s = g_visTrack[VisHash(rend)];
    if (s.rend.load(std::memory_order_relaxed) != rend) return false;
    uint64_t cf = s.culledFrame.load(std::memory_order_acquire);
    return cf != 0 && curFrame >= cf && (curFrame - cf) <= 1ULL;
}

// ---------------------------------------------------------------------------
// 1. Adaptive C_BaseAnimating::SetupBones Distance Cache + SSE2 Bone Translator
//    (IClientRenderable vt[16] — 2048 slots, translates distant moving skeletons!)
// ---------------------------------------------------------------------------
static constexpr size_t kBoneCacheSlots = 2048; // power of 2
static constexpr int    kMaxCachedBones = 128;

struct PoseTask;
struct BoneCacheSlot {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    void*     renderable  = nullptr;
    uint64_t  lastFrame   = 0;
    int       numBones    = 0;
    int       boneMask    = 0;
    Vec3      lastOrigin  = {};
    Matrix3x4 primary[kMaxCachedBones];
    Matrix3x4* bones = primary;
    PoseTask* pose = nullptr;
    // Speculate only after a draw actually requested a translated cache hit.
    uint64_t lastDemand = ~uint64_t(0);
    bool wantsPose(uint64_t pass) const {
        return pass>=lastDemand && pass-lastDemand<=12;
    }
};

static BoneCacheSlot* g_boneCache = nullptr;

// Baseline x86-64 SSE2 bone copy + world-origin translation (0 extra pass, works on 100% of CPUs!)
static inline void CopyAndTranslateBones(Matrix3x4* __restrict dst, const Matrix3x4* __restrict src,
                                         int n, float mx, float my, float mz) {
    const __m128 d0 = _mm_set_ps(mx, 0.0f, 0.0f, 0.0f);
    const __m128 d1 = _mm_set_ps(my, 0.0f, 0.0f, 0.0f);
    const __m128 d2 = _mm_set_ps(mz, 0.0f, 0.0f, 0.0f);
    const float* s = reinterpret_cast<const float*>(src);
    float*       d = reinterpret_cast<float*>(dst);
    for (int i = 0; i < n; ++i, s += 12, d += 12) {
        _mm_storeu_ps(d + 0, _mm_add_ps(_mm_loadu_ps(s + 0), d0));
        _mm_storeu_ps(d + 4, _mm_add_ps(_mm_loadu_ps(s + 4), d1));
        _mm_storeu_ps(d + 8, _mm_add_ps(_mm_loadu_ps(s + 8), d2));
    }
}

// v3.6 Camera clip-plane row (WorldToScreenMatrix row 3) for lock-free behind-camera SetupBones culling
static float             g_camClipRowW[4] = {};
static std::atomic<bool> g_camClipRowValid{false};

// Win64 SetupBones reads the full 8-byte time argument, including threaded calls.
using FnSetupBones = bool (*)(void* renderable, Matrix3x4* pBoneToWorldOut, int nMaxBones, int boneMask, double currentTime);
static FnSetupBones g_origSetupBones = nullptr;

static inline size_t HashPtr(const void* p) {
    uintptr_t x = reinterpret_cast<uintptr_t>(p) >> 4;
    x ^= x >> 16;
    x *= 0x45d9f3bU;
    x ^= x >> 16;
    return static_cast<size_t>(x) & (kBoneCacheSlots - 1);
}

#include "pose_worker.h"
static ProcessStorage<PoseWorker> g_posesStorage;
static auto& g_poses = g_posesStorage.get();
static PoseTask* g_poseStorage = nullptr;

// On the main thread we already have the entity origin during animation.
// Queue only previously cached moving poses. SetupBones retains all original
// distance, mask, age, local player, and visibility checks.
static void PreparePose(void* rend, const Vec3& org, uint64_t pass) {
    const auto& cfg = g_cfg;
    if (!g_poseStorage || !cfg.enable_bone_cache || !cfg.parallel_scene || !frame::mode() ||
        GetCurrentThreadId()!=frame::owner.load(std::memory_order_relaxed)) return;
    const auto key = HashPtr(rend);
    auto& slot = g_boneCache[key];
    if (slot.lock.test_and_set(std::memory_order_acquire)) return;
    if (slot.renderable == rend && slot.numBones >= 32 && slot.wantsPose(pass) && pass-slot.lastFrame < 4) {
        Vec3 d{org.x-slot.lastOrigin.x,org.y-slot.lastOrigin.y,org.z-slot.lastOrigin.z};
        const float sq = d.x*d.x + d.y*d.y + d.z*d.z;
        if (sq>=1 && sq<4096) {
            slot.pose = &g_poseStorage[key];
            if (g_poses.submit(*slot.pose,slot.bones,slot.numBones,d))
                frame::poseQueued.fetch_add(1,std::memory_order_relaxed);
        }
    }
    slot.lock.clear(std::memory_order_release);
}

static bool Hook_SetupBones(void* renderable, Matrix3x4* pBoneToWorldOut, int nMaxBones, int boneMask, double currentTime) {
    frame::PassTimer timing(frame::Bones);
    g_stats.bones_total_calls.fetch_add(1, std::memory_order_relaxed);
    // Native threaded setup builds Source's internal cache with no caller
    // output. Never touch the scene snapshot or pose locks for those calls.
    if (!pBoneToWorldOut)
        return g_origSetupBones(renderable,nullptr,nMaxBones,boneMask,currentTime);

    const auto& cfg = g_cfg;
    if (!OptimizeScene(cfg) || !cfg.enable_bone_cache || !g_boneCache || !renderable ||
        nMaxBones <= 0 || nMaxBones > kMaxCachedBones || !g_camValid.load(std::memory_order_relaxed)) {
        return g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    }

    // Never throttle LocalPlayer!
    if (renderable == g_localRenderable.load(std::memory_order_relaxed)) {
        return g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    }

    // Compute squared distance from camera (viewmodels are at dist ~ 0 -> never throttled)
    const Vec3& org = RenderableGetOrigin(renderable);
    float dx = org.x - g_camOrigin.x;
    float dy = org.y - g_camOrigin.y;
    float dz = org.z - g_camOrigin.z;
    float distSq = dx * dx + dy * dy + dz * dz;

    if (distSq < (250.0f * 250.0f)) {
        return g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    }

    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
    bool behindWall = WasRecentlyHiZCulled(renderable, curFrame);

    // Behind-Camera Frustum Check (> 250u away)
    bool behindCam = false;
    if (!behindWall && g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y + g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -24.0f) {
            behindCam = true;
        }
    }

    float closeDist = (cfg.preset == TurboPreset::Extreme) ? 450.0f : 700.0f;
    // Close range, visible & in front of camera: always full 100% bone update rate!
    if (!behindCam && !behindWall && distSq < (closeDist * closeDist)) {
        return g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    }

    // Adaptive update cadence:
    //   Behind camera or behind solid BSP wall: 8 frames (12 in Extreme)
    //   Visible in front: 700..1500u -> 2 frames; >1500u -> 4 frames
    uint64_t interval = 2ULL;
    if (behindCam || behindWall) {
        interval = (cfg.preset == TurboPreset::Extreme) ? 12ULL : 8ULL;
    } else if (cfg.preset == TurboPreset::Extreme) {
        if (distSq >= (1500.0f * 1500.0f))      interval = 8ULL;
        else if (distSq >= (900.0f * 900.0f))   interval = 4ULL;
        else                                    interval = 2ULL;
    } else {
        interval = (distSq < (1500.0f * 1500.0f)) ? 2ULL : 4ULL;
    }

    BoneCacheSlot& slot = g_boneCache[HashPtr(renderable)];
    if (!slot.lock.test_and_set(std::memory_order_acquire)) {
        if (slot.renderable == renderable &&
            slot.numBones >= nMaxBones &&
            (boneMask & ~slot.boneMask) == 0 &&
            (curFrame - slot.lastFrame) < interval) {
            float mx = org.x - slot.lastOrigin.x;
            float my = org.y - slot.lastOrigin.y;
            float mz = org.z - slot.lastOrigin.z;
            float movedSq = mx * mx + my * my + mz * mz;
            // Allow up to 64u linear movement via SSE2 Bone-Matrix Translator (keeps running players glued to skeleton!)
            if (movedSq < (1.0f * 1.0f)) {
                std::memcpy(pBoneToWorldOut, slot.bones, size_t(nMaxBones) * sizeof(Matrix3x4));
                slot.lock.clear(std::memory_order_release);
                g_stats.bones_cached_hits.fetch_add(1, std::memory_order_relaxed);
                return true;
            } else if (movedSq < (64.0f * 64.0f)) {
                slot.lastDemand=curFrame;
                if (slot.pose && cfg.parallel_scene && frame::mode() &&
                    slot.pose->copy(pBoneToWorldOut,nMaxBones,{mx,my,mz})) {
                    frame::poseHits.fetch_add(1,std::memory_order_relaxed);
                } else {
                    CopyAndTranslateBones(pBoneToWorldOut, slot.bones, nMaxBones, mx, my, mz);
                }
                slot.lock.clear(std::memory_order_release);
                g_stats.bones_cached_hits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        slot.lock.clear(std::memory_order_release);
    }

    bool ok = g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    if (ok) {
        if (!slot.lock.test_and_set(std::memory_order_acquire)) {
            if (slot.pose) slot.pose->invalidate(slot.bones,slot.primary);
            if (slot.renderable!=renderable) slot.lastDemand=~uint64_t(0);
            slot.renderable = renderable;
            slot.lastFrame  = curFrame;
            slot.numBones   = nMaxBones;
            slot.boneMask   = boneMask;
            slot.lastOrigin = org;
            std::memcpy(slot.bones, pBoneToWorldOut, size_t(nMaxBones) * sizeof(Matrix3x4));
            slot.lock.clear(std::memory_order_release);
        }
    }
    return ok;
}

// ---------------------------------------------------------------------------
// 2. v6.0 Universal Parallel AVX2/SSE2 BSP Hi-Z Engine + 4x4 Min-Z Mip Pyramid
//    - 4+ physical cores: 256x144 (64x36 Min-Z mip), 4096 occluder tris, 2-4 workers!
//    - Weak <=3 core CPUs: 160x92 (40x23 Min-Z mip), 1536 tris, single-threaded!
//    - Runtime AVX2 dispatch (__attribute__((target("avx2,fma")))) with portable SSE2 fallback!
// ---------------------------------------------------------------------------
static constexpr int kHiZMaxW    = 256;
static constexpr int kHiZMaxH    = 144;
static constexpr int kHiZMaxMipW = kHiZMaxW / 4; // 64
static constexpr int kHiZMaxMipH = kHiZMaxH / 4; // 36

struct OccluderTri {
    Vec3  v0, v1, v2;
    float area;
};

// Transpose four adjacent BSP triangles once per map. Unused lanes in
// the last block are masked out. No game pointers cross a worker boundary.
struct alignas(16) TriangleBlock {
    __m128 x[3], y[3], z[3];
};

struct ScreenTri {
    float x0, y0, iw0;
    float x1, y1, iw1;
    float x2, y2, iw2;
    float invArea;
    float dx0, dy0, dx1, dy1, dx2, dy2;
    int   minX, maxX, minY, maxY;
};

struct HiZState {
    std::string              loadedMap;
    std::vector<OccluderTri> tris;
    std::vector<TriangleBlock> blocks;
    void packTriangles() {
        blocks.clear();
        if (tris.empty()) return;
        try { blocks.resize((tris.size()+3)/4); }
        catch (const std::bad_alloc&) { return; }
        for (size_t i=0;i<blocks.size();++i) {
            auto& block = blocks[i];
            auto get = [&](size_t j) -> const OccluderTri& {
                return tris[std::min(4*i+j,tris.size()-1)];
            };
            auto pack = [&](int k,Vec3 a,Vec3 b,Vec3 c,Vec3 d) {
                block.x[k]=_mm_setr_ps(a.x,b.x,c.x,d.x);
                block.y[k]=_mm_setr_ps(a.y,b.y,c.y,d.y);
                block.z[k]=_mm_setr_ps(a.z,b.z,c.z,d.z);
            };
            pack(0,get(0).v0,get(1).v0,get(2).v0,get(3).v0);
            pack(1,get(0).v1,get(1).v1,get(2).v1,get(3).v1);
            pack(2,get(0).v2,get(1).v2,get(2).v2,get(3).v2);
        }
    }
    int                      w = 160;
    int                      h = 92;
    int                      mipW = 40;
    int                      mipH = 23;
    size_t                   maxTris = 1536;
    bool                     useAVX2 = false;
    alignas(32) float        invW[kHiZMaxW * kHiZMaxH];
    alignas(32) float        mipMin[kHiZMaxMipW * kHiZMaxMipH];
    VMatrix                  mat{};
    VMatrix                  lastRasterMat{};
    bool                     hasRasterMat = false;
    bool                     needsRaster  = false;
    bool                     frameValid   = false;
    bool                     mapLoaded    = false;
};

static HiZState g_hiz;
static uint64_t g_mapGeneration = 0;

// Source BSP v19-21 minimal structures
#pragma pack(push, 1)
struct BspLump   { int32_t fileofs; int32_t filelen; int32_t version; char fourCC[4]; };
struct BspHeader { int32_t ident; int32_t version; BspLump lumps[64]; int32_t mapRevision; };
struct BspEdge   { uint16_t v[2]; };
struct BspFace {
    uint16_t planenum; uint8_t side; uint8_t onNode;
    int32_t firstedge; int16_t numedges; int16_t texinfo; int16_t dispinfo;
    int16_t surfaceFogVolumeID; uint8_t styles[4]; int32_t lightofs;
    float area; int32_t lightmapMins[2]; int32_t lightmapSize[2];
    int32_t origFace; uint16_t numPrims; uint16_t firstPrimID; uint32_t smoothingGroups;
};
struct BspTexInfo {
    float textureVecs[2][4];
    float lightmapVecs[2][4];
    int32_t flags;
    int32_t texdata;
};
struct BspTexData {
    Vec3 reflectivity;
    int32_t nameStringTableID;
    int32_t width, height, view_width, view_height;
};
struct BspModel {
    Vec3 mins, maxs, origin;
    int32_t headnode;
    int32_t firstface, numfaces;
};
#pragma pack(pop)

// IBaseFileSystem at VFileSystem022 + 8 (verified on GMod x64!)
using FnFS_Read  = int   (*)(void* baseFs, void* out, int size, void* handle);
using FnFS_Open  = void* (*)(void* baseFs, const char* name, const char* opts, const char* pathId);
using FnFS_Close = void  (*)(void* baseFs, void* handle);
using FnFS_Seek  = void  (*)(void* baseFs, void* handle, int pos, int seekType);

static bool IsMaterialConservativeOpaque(std::string_view mat) {
    // Material tokens are ASCII. Fold a name once, then restrict comparisons
    // at each position to tokens starting with the current character.
    static constexpr std::string_view tokens[] = {
        "glass", "window", "grate", "fence", "chain", "wire", "bars",
        "water", "nodraw", "clip", "invis", "trans", "decal", "sky",
        "tool", "trigger", "fog", "hint", "skip", "portal", "mirror",
        "foliage", "leaf", "leaves", "bush", "tree", "alpha", "mesh"
    };
    static_assert(std::size(tokens)<=32);
    static constexpr auto heads = [] {
        std::array<uint32_t,256> result{};
        for (unsigned i=0; i<std::size(tokens); ++i)
            result[unsigned(tokens[i].front())] |= uint32_t(1)<<i;
        return result;
    }();
    char lower[1024];
    if (mat.empty() || mat.size()>sizeof(lower)) return false;
    for (size_t i=0;i<mat.size();++i) {
        const auto c=mat[i];
        lower[i] = (c>='A' && c<='Z') ? char(c+('a'-'A')) : c;
    }
    std::string_view name(lower,mat.size());
    while (!name.empty()) {
        auto bits=heads[static_cast<unsigned char>(name.front())];
        while (bits) {
            if (name.starts_with(tokens[std::countr_zero(bits)])) return false;
            bits &= bits-1;
        }
        name.remove_prefix(1);
    }
    return true;
}

// Used only while loading a map. Publish an immutable context for one
// synchronous dispatch. All filesystem calls finish before jobs are published.
using MapTask = void (*)(const void*, unsigned, unsigned);
static MapTask g_mapTask = nullptr;
static const void* g_mapContext = nullptr;
template<class Task> static void RunMapTask(bool parallel, const Task& task);

static std::vector<uint8_t> ClassifyMaterials(const std::vector<int32_t>& offsets,
                                               const std::vector<char>& names,
                                               bool parallel) {
    std::vector<uint8_t> opaque(offsets.size());
    RunMapTask(parallel && offsets.size() >= 128, [&](unsigned slice, unsigned total) {
        for (size_t i = offsets.size()*slice/total; i < offsets.size()*(slice+1)/total; ++i) {
            const size_t start = size_t(offsets[i]);
            if (start >= names.size()) continue;
            const char* name = names.data() + start;
            const auto* end = static_cast<const char*>(std::memchr(name, 0,
                std::min<size_t>(names.size()-start, 1024)));
            if (end && end != name)
                opaque[i] = IsMaterialConservativeOpaque(std::string_view(name, end-name));
        }
    });
    return opaque;
}

static bool LoadBspOccluders(const char* levelName) {
    ++g_mapGeneration;
    g_hiz.tris.clear();
    g_hiz.blocks.clear();
    g_hiz.mapLoaded    = false;
    g_hiz.frameValid   = false;
    g_hiz.hasRasterMat = false;
    g_stats.hiz_occluder_tris.store(0, std::memory_order_relaxed);

    g_hiz.loadedMap.clear();
    if (!g_pFileSystem || !levelName || !levelName[0]) return false;
    // Negative cache until disconnect or a map change. Unsupported or
    // compressed BSP files must not trigger disk I/O on every view.
    g_hiz.loadedMap = levelName;

    void* baseFs = reinterpret_cast<uint8_t*>(g_pFileSystem) + 8;
    void** vt    = *reinterpret_cast<void***>(baseFs);
    if (!vt || !vt[0] || !vt[2] || !vt[3] || !vt[4]) return false;
    auto fnRead  = reinterpret_cast<FnFS_Read> (vt[0]);
    auto fnOpen  = reinterpret_cast<FnFS_Open> (vt[2]);
    auto fnClose = reinterpret_cast<FnFS_Close>(vt[3]);
    auto fnSeek  = reinterpret_cast<FnFS_Seek> (vt[4]);

    void* hFile = fnOpen(baseFs, levelName, "rb", "GAME");
    if (!hFile) return false;

    BspHeader hdr{};
    const bool hdrOk = (fnRead(baseFs, &hdr, sizeof(hdr), hFile) == sizeof(hdr)) &&
                 hdr.ident == 0x50534256 && hdr.version >= 19 && hdr.version <= 21;
    if (!hdrOk) {
        fnClose(baseFs, hFile);
        return false;
    }

    auto readLump = [&](int lumpIdx, auto& vec) -> bool {
        const BspLump& l = hdr.lumps[lumpIdx];
        if (l.fileofs < int(sizeof(BspHeader)) || l.fourCC[0] || l.fourCC[1] || l.fourCC[2] || l.fourCC[3] ||
            l.filelen <= 0 || l.filelen > 64 * 1024 * 1024) return false;
        using T = typename std::remove_reference<decltype(vec)>::type::value_type;
        if (l.filelen % sizeof(T) != 0) return false;
        try { vec.resize(size_t(l.filelen) / sizeof(T)); }
        catch (const std::bad_alloc&) { return false; }
        fnSeek(baseFs, hFile, l.fileofs, 0);
        return fnRead(baseFs, vec.data(), l.filelen, hFile) == l.filelen;
    };

    std::vector<Vec3>       verts;
    std::vector<BspEdge>    edges;
    std::vector<int32_t>    surfEdges;
    std::vector<BspFace>    faces;
    std::vector<BspTexInfo> texInfos;
    std::vector<BspTexData> texDatas;
    std::vector<int32_t>    strTable;
    std::vector<char>       strData;
    std::vector<BspModel>   models;

    bool ok = readLump(3,  verts)     &&
              readLump(12, edges)     &&
              readLump(13, surfEdges) &&
              readLump(7,  faces)     &&
              readLump(6,  texInfos)  &&
              readLump(14, models);

    // Require material names. Unidentified surfaces must not hide models.
    const bool hasMatNames = ok && readLump(2, texDatas) && readLump(44, strTable) && readLump(43, strData);
    fnClose(baseFs, hFile);

    if (models.empty() || !hasMatNames) return false;

    // Extract ONLY LUMP_MODELS[0] (permanent static worldspawn brushes — never doors/breakables!)
    const BspModel& world = models[0];
    if (world.firstface < 0 || world.numfaces <= 0 || size_t(world.firstface) >= faces.size()) return false;
    const size_t firstFace = world.firstface;
    const size_t faceCount = std::min<size_t>(faces.size()-firstFace, world.numfaces);

    // Exclude SURF_SKY(0x4) | SURF_WARP(0x8) | SURF_TRANS(0x10) | SURF_NOPORTAL(0x20) |
    //         SURF_TRIGGER(0x40) | SURF_NODRAW(0x80) | SURF_HINT(0x100) | SURF_SKIP(0x200) | SURF_SKY2D(0x2)
    constexpr int32_t kRejectSurfMask = 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200;

    const bool parallel = g_cfg.parallel_scene && frame::mode();
    const auto opaque = ClassifyMaterials(strTable, strData, parallel);
    std::vector<OccluderTri> ranges[5];
    bool failed[5]{};
    RunMapTask(parallel && faceCount >= 2048, [&](unsigned slice, unsigned total) {
        auto& candidates = ranges[slice];
        // A worker must never throw through its thread entry point.
        try { candidates.reserve(4096/total); }
        catch (const std::bad_alloc&) { failed[slice]=true; return; }
        const size_t begin = firstFace + faceCount*slice/total;
        const size_t end = firstFace + faceCount*(slice+1)/total;
        for (size_t fi = begin; fi < end; ++fi) {
            const BspFace& f = faces[fi];
            if (f.dispinfo >= 0) continue;           // Skip displacements
            if (f.numedges < 3 || f.numedges > 64) continue;
            if (!std::isfinite(f.area) || f.area < 8192.0f) continue;          // Only large solid walls/buildings (>= 90x90 units)
            if (f.texinfo < 0 || size_t(f.texinfo) >= texInfos.size()) continue;

            const BspTexInfo& ti = texInfos[f.texinfo];
            if (ti.flags & kRejectSurfMask) continue;

            if (size_t(ti.texdata) >= texDatas.size()) continue;
            const size_t id = size_t(texDatas[ti.texdata].nameStringTableID);
            if (id >= opaque.size() || !opaque[id]) continue;

            // Collect face polygon vertices
            Vec3 poly[64];
            int  polyN = 0;
            for (int e = 0; e < f.numedges && polyN < 64; ++e) {
                int64_t seIdx = int64_t(f.firstedge) + e;
                if (seIdx < 0 || size_t(seIdx) >= surfEdges.size()) { polyN = 0; break; }
                int32_t se = surfEdges[seIdx];
                uint32_t edgeIdx = static_cast<uint32_t>(se >= 0 ? se : -int64_t(se));
                if (edgeIdx >= edges.size()) { polyN = 0; break; }
                uint16_t vIdx = (se >= 0) ? edges[edgeIdx].v[0] : edges[edgeIdx].v[1];
                if (vIdx >= verts.size()) { polyN = 0; break; }
                const Vec3 v = verts[vIdx];
                if (!(std::abs(v.x)<=65536 && std::abs(v.y)<=65536 && std::abs(v.z)<=65536)) {
                    polyN = 0;
                    break;
                }
                poly[polyN++] = v;
            }
            if (polyN < 3) continue;

            // Compute face centroid and shrink polygon inward by 4% for 100% conservative corner safety
            Vec3 cen{0, 0, 0};
            for (int i = 0; i < polyN; ++i) {
                cen.x += poly[i].x; cen.y += poly[i].y; cen.z += poly[i].z;
            }
            float invN = 1.0f / float(polyN);
            cen.x *= invN; cen.y *= invN; cen.z *= invN;

            for (int i = 0; i < polyN; ++i) {
                poly[i].x = poly[i].x * 0.96f + cen.x * 0.04f;
                poly[i].y = poly[i].y * 0.96f + cen.y * 0.04f;
                poly[i].z = poly[i].z * 0.96f + cen.z * 0.04f;
            }

            // Bound temporary geometry on unusually large maps. A skipped
            // map falls back to Source, never a partial depth buffer.
            if (candidates.size()+size_t(polyN-2)>262144) {
                failed[slice]=true;
                return;
            }
            try {
                for (int i=1; i+1<polyN; ++i)
                    candidates.push_back({poly[0],poly[i],poly[i+1],f.area});
            } catch (const std::bad_alloc&) { failed[slice]=true; return; }
        }
    });
    for (bool error:failed) if (error) return false;
    // Concatenate in original face order before nth_element. Equal-area
    // triangles must receive the same tie breaking as in the serial path.
    size_t count = 0;
    for (auto& range : ranges) count += range.size();
    auto candidates = std::move(ranges[0]);
    candidates.reserve(count);
    for (unsigned i=1; i<5; ++i)
        candidates.insert(candidates.end(), ranges[i].begin(), ranges[i].end());

    // Keep largest solid world walls first (up to adaptive g_hiz.maxTris: 4096 on 4+ cores, 1536 on weak CPUs)
    const size_t maxTris = g_hiz.maxTris;
    if (candidates.size() > maxTris) {
        std::nth_element(candidates.begin(), candidates.begin() + maxTris, candidates.end(),
                         [](const OccluderTri& a, const OccluderTri& b) { return a.area > b.area; });
        candidates.resize(maxTris);
    }

    // Reuse only the retained geometry, not the whole BSP scratch capacity.
    g_hiz.tris.assign(candidates.begin(),candidates.end());
    g_hiz.packTriangles();
    g_hiz.mapLoaded = !g_hiz.tris.empty();
    g_stats.hiz_occluder_tris.store(g_hiz.tris.size(), std::memory_order_relaxed);
    TurboLog("HiZ v6.0: Loaded %zu solid worldspawn/func_detail occluder tris (%dx%d + %dx%d MinZ mip, %s, workers=%u) from %s",
             g_hiz.tris.size(), g_hiz.w, g_hiz.h, g_hiz.mipW, g_hiz.mipH,
             g_hiz.useAVX2 ? "AVX2" : "SSE2", EnginePatch_GetHiZWorkerCount(), levelName);
    return g_hiz.mapLoaded;
}

static inline bool ProjectPointInvW(const VMatrix& M, const Vec3& p, float& sx, float& sy, float& invW, const HiZState& view=g_hiz) {
    float w = M.m[3][0] * p.x + M.m[3][1] * p.y + M.m[3][2] * p.z + M.m[3][3];
    if (w <= 12.0f) return false;
    invW = 1.0f / w;
    float nx = (M.m[0][0] * p.x + M.m[0][1] * p.y + M.m[0][2] * p.z + M.m[0][3]) * invW;
    float ny = (M.m[1][0] * p.x + M.m[1][1] * p.y + M.m[1][2] * p.z + M.m[1][3]) * invW;
    sx = (nx * 0.5f + 0.5f) * float(view.w);
    sy = (0.5f - ny * 0.5f) * float(view.h);
    return true;
}

static inline float EdgeFn(float ax, float ay, float bx, float by, float cx, float cy) {
    return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
}

// Map data and matrix are immutable until the join. Consume disjoint
// contiguous ranges in input order, without a merge pass or shared appends.
struct alignas(64) ProjectedRange {
    std::vector<ScreenTri> tris;
    uint64_t pixels = 0;
};
static ProjectedRange g_projected[5]; // main + at most four pool threads
static unsigned g_projectedCount = 1;
struct ProjectedBox {
    int x0, x1, y0, y1;
    float threshold;
};

static bool ProjectModelBox(const Vec3& org, const Vec3& bmin, const Vec3& bmax, ProjectedBox& box, const HiZState& view=g_hiz) {
    // Conservative +24 unit AABB padding on every axis so peeking limbs/weapons NEVER pop
    float x0 = org.x + bmin.x - 24.0f, x1 = org.x + bmax.x + 24.0f;
    float y0 = org.y + bmin.y - 24.0f, y1 = org.y + bmax.y + 24.0f;
    float z0 = org.z + bmin.z - 24.0f, z1 = org.z + bmax.z + 24.0f;

    // Two faces, four independent corners each. Keep the scalar order of
    // operations and full precision division, including at pixel boundaries.
    const __m128 x = _mm_setr_ps(x0,x1,x0,x1);
    const __m128 y = _mm_setr_ps(y0,y0,y1,y1);
    const __m128 half = _mm_set1_ps(0.5f);
    __m128 sx[2], sy[2], iw[2];
    for (int i=0; i<2; ++i) {
        const __m128 z = _mm_set1_ps(i ? z1 : z0);
        auto dot = [&](int row) {
            const auto& r = view.mat.m[row];
            auto xy = _mm_add_ps(_mm_mul_ps(x,_mm_set1_ps(r[0])),_mm_mul_ps(y,_mm_set1_ps(r[1])));
            return _mm_add_ps(_mm_add_ps(xy,_mm_mul_ps(z,_mm_set1_ps(r[2]))),_mm_set1_ps(r[3]));
        };
        const __m128 w = dot(3);
        if (_mm_movemask_ps(_mm_cmpgt_ps(w,_mm_set1_ps(12))) != 15) return false;
        iw[i] = _mm_div_ps(_mm_set1_ps(1),w);
        sx[i] = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(dot(0),iw[i]),half),half),_mm_set1_ps(float(view.w)));
        sy[i] = _mm_mul_ps(_mm_sub_ps(half,_mm_mul_ps(_mm_mul_ps(dot(1),iw[i]),half)),_mm_set1_ps(float(view.h)));
    }
    auto reduce = []<bool Min>(__m128 a, __m128 b) {
        auto pair = [](__m128 u,__m128 v) { return Min ? _mm_min_ps(u,v) : _mm_max_ps(u,v); };
        auto v = pair(a,b);
        v = pair(v,_mm_movehl_ps(v,v));
        return _mm_cvtss_f32(pair(v,_mm_shuffle_ps(v,v,0x55)));
    };
    const float minSX = reduce.operator()<true>(sx[0],sx[1]);
    const float minSY = reduce.operator()<true>(sy[0],sy[1]);
    const float maxSX = reduce.operator()<false>(sx[0],sx[1]);
    const float maxSY = reduce.operator()<false>(sy[0],sy[1]);
    const float maxBoxInvW = reduce.operator()<false>(iw[0],iw[1]);

    const int W    = view.w;
    const int H    = view.h;

    // Clip before converting. A large projected coordinate can exceed int
    // even when the clipped rectangle itself lies inside the viewport.
    if (!(minSX<W && minSY<H && maxSX>-1 && maxSY>-1 &&
          minSX<=maxSX && minSY<=maxSY)) return false;
    const int ix0=int(std::max(0.0f,minSX)), iy0=int(std::max(0.0f,minSY));
    const int ix1=int(std::ceil(std::min(float(W-1),maxSX)));
    const int iy1=int(std::ceil(std::min(float(H-1),maxSY)));

    // Require solid wall to be strictly >= 3% closer across EVERY covered Hi-Z cell
    const float thresholdInvW = maxBoxInvW * 1.03f;

    box = {ix0, ix1, iy0, iy1, thresholdInvW};
    return true;
}

static bool TestModelBox(const ProjectedBox& box, const HiZState& view=g_hiz) {
    const auto [ix0,ix1,iy0,iy1,thresholdInvW] = box;
    const int W = view.w, mipW = view.mipW;
    // Fast Level-1 4x4 Conservative Min-Z Mip Check (1-4 reads for 90% of occluded entities!)
    const int mx0 = ix0 >> 2, mx1 = ix1 >> 2;
    const int my0 = iy0 >> 2, my1 = iy1 >> 2;
    bool allCoarseOccluded = true;
    for (int my = my0; my <= my1 && allCoarseOccluded; ++my) {
        const float* mrow = view.mipMin + my * mipW;
        for (int mx = mx0; mx <= mx1; ++mx) {
            if (mrow[mx] <= thresholdInvW) {
                allCoarseOccluded = false;
                break;
            }
        }
    }
    if (allCoarseOccluded) return true;

    // Refine on fine grid only when straddling an occluder edge
    for (int py = iy0; py <= iy1; ++py) {
        const float* row = view.invW + py * W;
        for (int px = ix0; px <= ix1; ++px) {
            if (row[px] <= thresholdInvW) {
                return false; // At least one pixel potentially visible!
            }
        }
    }
    return true;
}

// Numeric projections and depth-test results expire with the exact raster
// generation or a change of bounds. No engine handles persist here.
struct ModelCandidates {
    static constexpr unsigned capacity = 4096;
    struct Candidate {
        Vec3 origin, mins, maxs;
        ProjectedBox box;
        bool onScreen;
        bool tested, hidden;
        uint64_t matrixId;
    };
    Candidate items[capacity]{};
    uint16_t active[capacity]{};
    bool touched[capacity]{};
    uint32_t seen[capacity]{};
    uint32_t view = 1;
    uint64_t matrixId = 1;
    unsigned size = 0;
    void advance() {
        unsigned live = 0;
        for (unsigned i=0; i<size; ++i) {
            const unsigned key = active[i];
            if (seen[key] == view) active[live++] = uint16_t(key);
            else touched[key] = false;
        }
        size = live;
        ++view;
    }
    bool prepared = false;
    bool collect = false;
    bool projectInRaster = false;

    void clear() {
        for (unsigned i=0; i<size; ++i) touched[active[i]] = false;
        size = 0;
        prepared = collect = projectInRaster = false;
    }
    void project(unsigned slice, unsigned total) {
        if (!prepared) return;
        for (unsigned i=size*slice/total; i<size*(slice+1)/total; ++i) {
            auto& item = items[active[i]];
            item.onScreen = ProjectModelBox(item.origin, item.mins, item.maxs, item.box);
            item.tested = false;
            item.matrixId = matrixId;
        }
    }
    // A band owns whole 4-row mip cells. Boxes crossing a boundary
    // fall back to the draw thread after Join. Fused projection may
    // inspect only its own slice until the other projections finish.
    void testBand(unsigned slice, unsigned total, int y0, int y1) {
        if (!prepared || total<2) return;
        const unsigned first = projectInRaster ? size*slice/total : 0;
        const unsigned last = projectInRaster ? size*(slice+1)/total : size;
        for (unsigned i=first; i<last; ++i) {
            auto& item = items[active[i]];
            if (!item.onScreen || item.box.y0<y0 || item.box.y1>=y1) continue;
            item.hidden = TestModelBox(item.box);
            item.tested = true;
        }
    }
    bool lookup(unsigned key, const Vec3& org, const Vec3& lo, const Vec3& hi, ProjectedBox& out) {
        seen[key] = view;
        auto& item = items[key];
        if (touched[key] && item.matrixId == matrixId &&
            !std::memcmp(&org,&item.origin,sizeof(Vec3)) &&
            !std::memcmp(&lo,&item.mins,sizeof(Vec3)) &&
            !std::memcmp(&hi,&item.maxs,sizeof(Vec3))) {
            if (item.onScreen) out = item.box;
            return item.onScreen;
        }
        if (!touched[key]) {
            active[size++] = uint16_t(key);
            touched[key] = true;
        }
        item.tested = false;
        item.origin = org;
        item.mins = lo;
        item.maxs = hi;
        item.onScreen = ProjectModelBox(org,lo,hi,item.box);
        item.matrixId = matrixId;
        if (item.onScreen) out = item.box;
        return item.onScreen;
    }
};
static ModelCandidates g_models;
static ModelCandidates g_propModels;
// Small Source batches never justify another worker wake-up. Project
// their previous numeric bounds alongside the next camera's BSP work.
static void ProjectPropSlice(unsigned slice, unsigned count) {
    if (!g_propModels.prepared) return;
    g_propModels.project(slice,count);
    if (slice && frame::enabled.load(std::memory_order_relaxed) && GetCurrentThreadId()!=frame::owner.load(std::memory_order_relaxed)) {
        unsigned n = g_propModels.size;
        frame::workerBoxes.fetch_add(n*(slice+1)/count-n*slice/count,std::memory_order_relaxed);
    }
}

static void ProjectScalar(const HiZState& view, ProjectedRange& range, unsigned slice, unsigned count) {
    const VMatrix& mat = view.mat;
    const size_t begin = view.tris.size() * slice / count;
    const size_t end = view.tris.size() * (slice + 1) / count;
    auto& out = range.tris;
    out.clear();
    uint64_t pixels = 0;
    out.reserve(end - begin);
    const int maxWm1 = view.w - 1;
    const int maxHm1 = view.h - 1;
    for (size_t i = begin; i < end; ++i) {
        const OccluderTri& t = view.tris[i];
        float x0, y0, iw0, x1, y1, iw1, x2, y2, iw2;
        if (!ProjectPointInvW(mat, t.v0, x0, y0, iw0,view)) continue;
        if (!ProjectPointInvW(mat, t.v1, x1, y1, iw1,view)) continue;
        if (!ProjectPointInvW(mat, t.v2, x2, y2, iw2,view)) continue;

        float area = EdgeFn(x0, y0, x1, y1, x2, y2);
        if (std::fabs(area) < 6.0f) continue;
        if (area < 0.0f) {
            std::swap(x1, x2); std::swap(y1, y2); std::swap(iw1, iw2);
            area = -area;
        }
        const float left=std::max(0.0f,std::min({x0,x1,x2}));
        const float right=std::min(float(maxWm1),std::max({x0,x1,x2}));
        const float top=std::max(0.0f,std::min({y0,y1,y2}));
        const float bottom=std::min(float(maxHm1),std::max({y0,y1,y2}));
        if (!(left<=right && top<=bottom)) continue;
        const int minX=int(std::ceil(left)),maxX=int(right);
        const int minY=int(std::ceil(top)),maxY=int(bottom);
        if (minX > maxX || minY > maxY) continue;

        ScreenTri st;
        st.x0 = x0; st.y0 = y0; st.iw0 = iw0;
        st.x1 = x1; st.y1 = y1; st.iw1 = iw1;
        st.x2 = x2; st.y2 = y2; st.iw2 = iw2;
        st.invArea = 1.0f / area;
        st.dx0 = y2 - y1; st.dy0 = x1 - x2;
        st.dx1 = y0 - y2; st.dy1 = x2 - x0;
        st.dx2 = y1 - y0; st.dy2 = x0 - x1;
        st.minX = minX; st.maxX = maxX;
        st.minY = minY; st.maxY = maxY;
        out.push_back(st);
        pixels += uint64_t(maxX-minX+1) * (maxY-minY+1);
    }
    range.pixels = pixels;
}

// Four triangles at a time, preserving the scalar order of operations.
// Do not use reciprocal approximations or FMA here. Subpixel differences
// change edge coverage when a projected vertex lands on a pixel boundary.
static void ProjectGeometry(const HiZState& view, ProjectedRange& range, unsigned slice, unsigned count) {
    if (view.blocks.empty()) return ProjectScalar(view,range,slice,count);
    const size_t begin = view.blocks.size()*slice/count;
    const size_t end = view.blocks.size()*(slice+1)/count;
    auto& out=range.tris;
    out.clear();
    out.reserve(4*(end-begin));
    uint64_t pixels=0;
    const auto zero=_mm_setzero_ps(), one=_mm_set1_ps(1), half=_mm_set1_ps(0.5f);
    const auto width=_mm_set1_ps(float(view.w)), height=_mm_set1_ps(float(view.h));
    const auto limitX=_mm_sub_ps(width,one), limitY=_mm_sub_ps(height,one);
    auto dot = [&](const TriangleBlock& block,int vertex,int row) {
        const auto* m=view.mat.m[row];
        const auto xy=_mm_add_ps(_mm_mul_ps(block.x[vertex],_mm_set1_ps(m[0])),
                                 _mm_mul_ps(block.y[vertex],_mm_set1_ps(m[1])));
        return _mm_add_ps(_mm_add_ps(xy,_mm_mul_ps(block.z[vertex],_mm_set1_ps(m[2]))),_mm_set1_ps(m[3]));
    };
    auto min3=[](__m128 a,__m128 b,__m128 c) {return _mm_min_ps(_mm_min_ps(a,b),c);};
    auto max3=[](__m128 a,__m128 b,__m128 c) {return _mm_max_ps(_mm_max_ps(a,b),c);};
    for (size_t i=begin; i<end; ++i) {
        const auto& block=view.blocks[i];
        const __m128 w[3]={dot(block,0,3),dot(block,1,3),dot(block,2,3)};
        auto valid = _mm_cmpgt_ps(min3(w[0],w[1],w[2]),_mm_set1_ps(12));
        if (!_mm_movemask_ps(valid)) continue;
        __m128 iw[3], x[3], y[3];
        for (int k=0;k<3;++k) {
            iw[k]=_mm_div_ps(one,_mm_max_ps(w[k],one));
            x[k]=_mm_mul_ps(width,_mm_add_ps(_mm_mul_ps(_mm_mul_ps(dot(block,k,0),iw[k]),half),half));
            y[k]=_mm_mul_ps(height,_mm_sub_ps(half,_mm_mul_ps(_mm_mul_ps(dot(block,k,1),iw[k]),half)));
        }
        const auto x0=_mm_max_ps(min3(x[0],x[1],x[2]),zero);
        const auto x1=_mm_min_ps(max3(x[0],x[1],x[2]),limitX);
        const auto y0=_mm_max_ps(min3(y[0],y[1],y[2]),zero);
        const auto y1=_mm_min_ps(max3(y[0],y[1],y[2]),limitY);
        valid=_mm_and_ps(valid,_mm_and_ps(_mm_cmple_ps(x0,x1),_mm_cmple_ps(y0,y1)));
        if (!_mm_movemask_ps(valid)) continue;
        const auto area=_mm_sub_ps(_mm_mul_ps(_mm_sub_ps(x[2],x[0]),_mm_sub_ps(y[1],y[0])),
                                   _mm_mul_ps(_mm_sub_ps(y[2],y[0]),_mm_sub_ps(x[1],x[0])));
        const auto magnitude=_mm_andnot_ps(_mm_set1_ps(-0.0f),area);
        valid=_mm_and_ps(valid,_mm_cmpge_ps(magnitude,_mm_set1_ps(6)));
        int lanes=_mm_movemask_ps(valid);
        if (!lanes) continue;
        if (i*4+4>view.tris.size()) lanes &= (1<<(view.tris.size()-i*4))-1;
        while (lanes) {
            const int j=std::countr_zero(unsigned(lanes));
            lanes &= lanes-1;
            const int minX=int(x0[j])+(float(int(x0[j]))<x0[j]), maxX=int(x1[j]);
            const int minY=int(y0[j])+(float(int(y0[j]))<y0[j]), maxY=int(y1[j]);
            if (minX>maxX || minY>maxY) continue;
            const int a=area[j]<0 ? 2 : 1, b=3-a;
            out.push_back({x[0][j],y[0][j],iw[0][j], x[a][j],y[a][j],iw[a][j], x[b][j],y[b][j],iw[b][j],
                           1.0f/magnitude[j], y[b][j]-y[a][j],x[a][j]-x[b][j], y[0][j]-y[b][j],x[b][j]-x[0][j],
                           y[a][j]-y[0][j],x[0][j]-x[a][j],minX,maxX,minY,maxY});
            pixels+=uint64_t(maxX-minX+1)*(maxY-minY+1);
        }
    }
    range.pixels=pixels;
}

static void ProjectSlice(unsigned slice, unsigned count) {
    ProjectGeometry(g_hiz,g_projected[slice],slice,count);
    g_models.project(slice,count);
    ProjectPropSlice(slice,count);
}

// Interleave probes on changing views. Include worker wakeup and barrier
// costs, require a 10% advantage and recheck periodically as load changes.
struct ProjectionPolicy {
    unsigned step = 0;
    uint64_t serial = 0, parallel = 0;
    unsigned slowJobs = 0;
    bool preferred = false;
    bool choose() const { return step < 32 ? (step & 1) != 0 : preferred; }
    void record(bool pool, uint64_t ticks) {
        if (step < 32) (pool ? parallel : serial) += ticks;
        if (++step == 32) preferred = parallel * 10 < serial * 9;
        // A busy machine can change scheduling mid-window. Stop using
        // the pool after three long dispatches until the next probe.
        if (step > 32 && pool && ticks * 16 > serial * 2 && ++slowJobs >= 3)
            preferred = false;
        if (step == 512) { step = slowJobs = 0; serial = parallel = 0; }
    }
};
static ProjectionPolicy g_projectionPolicy;
static ProjectionPolicy g_bandPolicy[3];
static bool g_preserveSerialEdges = false;
static std::vector<const ScreenTri*> g_bands[5];

// Only index triangles touching each band. Projected geometry is held
// stable until all readers finish. No calls into Source from these jobs.
static void BinScreenTriangles(unsigned count) {
    for (unsigned i=0; i<count; ++i) g_bands[i].clear();
    for (unsigned part=0; part<g_projectedCount; ++part) {
        for (const auto& tri : g_projected[part].tris) {
            for (unsigned i=0; i<count; ++i) {
                int lo = int(g_hiz.mipH*i/count)*4;
                int hi = int(g_hiz.mipH*(i+1)/count)*4;
                if (tri.minY < hi && tri.maxY >= lo) g_bands[i].push_back(&tri);
            }
        }
    }
}

// Runtime-dispatched 8-wide AVX2 rasterizer band kernel (NEVER called on CPUs without AVX2!)
__attribute__((target("avx2,fma")))
static void RasterizeBand_AVX2(int bandY0, int bandY1, unsigned slice, bool binned,
    HiZState& view=g_hiz, const ProjectedRange* ranges=g_projected,
    unsigned rangeCount=g_projectedCount, bool preserve=g_preserveSerialEdges) {
    const int W = view.w;
    std::memset(view.invW + bandY0 * W, 0, size_t(bandY1 - bandY0) * size_t(W) * sizeof(float));

    const __m256 vZero = _mm256_setzero_ps();
    const __m256 vOff  = _mm256_setr_ps(0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f);

    const unsigned parts = binned ? 1u : rangeCount;
    for (unsigned part = 0; part < parts; ++part) {
      const auto& tris = ranges[part].tris;
      const auto* band = binned ? &g_bands[slice] : nullptr;
      const size_t n = binned ? band->size() : tris.size();
      for (size_t i = 0; i < n; ++i) {
        const ScreenTri& t = binned ? *(*band)[i] : tris[i];
        if (t.maxY < bandY0 || t.minY >= bandY1) continue;
        int y0 = std::max(t.minY, bandY0);
        int y1 = std::min(t.maxY, bandY1 - 1);

        const float startX = float(t.minX) + 0.5f;
        // Match the old serial path bit for bit, including accumulated
        // floating point rounding at newly introduced band boundaries.
        const int origin = preserve ? t.minY : y0;
        const float startY = float(origin) + 0.5f;
        float rowW0 = EdgeFn(t.x1, t.y1, t.x2, t.y2, startX, startY);
        float rowW1 = EdgeFn(t.x2, t.y2, t.x0, t.y0, startX, startY);
        float rowW2 = EdgeFn(t.x0, t.y0, t.x1, t.y1, startX, startY);
        for (int y = origin; y < y0; ++y) {
            rowW0 += t.dy0;
            rowW1 += t.dy1;
            rowW2 += t.dy2;
        }

        const __m256 vDx0  = _mm256_set1_ps(t.dx0);
        const __m256 vDx1  = _mm256_set1_ps(t.dx1);
        const __m256 vDx2  = _mm256_set1_ps(t.dx2);
        const __m256 vDx08 = _mm256_set1_ps(t.dx0 * 8.0f);
        const __m256 vDx18 = _mm256_set1_ps(t.dx1 * 8.0f);
        const __m256 vDx28 = _mm256_set1_ps(t.dx2 * 8.0f);
        const __m256 vIw0  = _mm256_set1_ps(t.iw0 * t.invArea);
        const __m256 vIw1  = _mm256_set1_ps(t.iw1 * t.invArea);
        const __m256 vIw2  = _mm256_set1_ps(t.iw2 * t.invArea);
        const __m256 vO0   = _mm256_mul_ps(vDx0, vOff);
        const __m256 vO1   = _mm256_mul_ps(vDx1, vOff);
        const __m256 vO2   = _mm256_mul_ps(vDx2, vOff);

        for (int py = y0; py <= y1; ++py) {
            float* row = view.invW + py * W;
            int px = t.minX;
            __m256 vw0 = _mm256_add_ps(_mm256_set1_ps(rowW0), vO0);
            __m256 vw1 = _mm256_add_ps(_mm256_set1_ps(rowW1), vO1);
            __m256 vw2 = _mm256_add_ps(_mm256_set1_ps(rowW2), vO2);

            for (; px + 7 <= t.maxX; px += 8) {
                __m256 m0 = _mm256_cmp_ps(vw0, vZero, _CMP_GE_OQ);
                __m256 m1 = _mm256_cmp_ps(vw1, vZero, _CMP_GE_OQ);
                __m256 m2 = _mm256_cmp_ps(vw2, vZero, _CMP_GE_OQ);
                __m256 m  = _mm256_and_ps(_mm256_and_ps(m0, m1), m2);
                __m256 iw  = _mm256_fmadd_ps(vw0, vIw0, _mm256_fmadd_ps(vw1, vIw1, _mm256_mul_ps(vw2, vIw2)));
                __m256 cur = _mm256_loadu_ps(row + px);
                // Depth starts at zero and only increases. A masked
                // zero is an identity for max, avoiding a second blend.
                _mm256_storeu_ps(row + px, _mm256_max_ps(cur,_mm256_and_ps(m,iw)));
                vw0 = _mm256_add_ps(vw0, vDx08);
                vw1 = _mm256_add_ps(vw1, vDx18);
                vw2 = _mm256_add_ps(vw2, vDx28);
            }
            if (px <= t.maxX) {
                float step = float(px - t.minX);
                float w0 = rowW0 + t.dx0 * step;
                float w1 = rowW1 + t.dx1 * step;
                float w2 = rowW2 + t.dx2 * step;
                for (; px <= t.maxX; ++px) {
                    const bool inside = (w0>=0.0f) & (w1>=0.0f) & (w2>=0.0f);
                    const float iw = (w0 * t.iw0 + w1 * t.iw1 + w2 * t.iw2) * t.invArea;
                    row[px] = std::max(row[px],inside ? iw : 0.0f);
                    w0 += t.dx0; w1 += t.dx1; w2 += t.dx2;
                }
            }
            rowW0 += t.dy0;
            rowW1 += t.dy1;
            rowW2 += t.dy2;
        }
      }
    }
}

// Universal baseline x86-64 SSE2 4-wide rasterizer band kernel (works on 100% of x64 CPUs!)
static void RasterizeBand_SSE2(int bandY0, int bandY1, unsigned slice, bool binned,
    HiZState& view=g_hiz, const ProjectedRange* ranges=g_projected,
    unsigned rangeCount=g_projectedCount, bool preserve=g_preserveSerialEdges) {
    const int W = view.w;
    std::memset(view.invW + bandY0 * W, 0, size_t(bandY1 - bandY0) * size_t(W) * sizeof(float));

    const __m128 vZero = _mm_setzero_ps();
    const __m128 vOff  = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);

    const unsigned parts = binned ? 1u : rangeCount;
    for (unsigned part = 0; part < parts; ++part) {
      const auto& tris = ranges[part].tris;
      const auto* band = binned ? &g_bands[slice] : nullptr;
      const size_t n = binned ? band->size() : tris.size();
      for (size_t i = 0; i < n; ++i) {
        const ScreenTri& t = binned ? *(*band)[i] : tris[i];
        if (t.maxY < bandY0 || t.minY >= bandY1) continue;
        int y0 = std::max(t.minY, bandY0);
        int y1 = std::min(t.maxY, bandY1 - 1);

        const float startX = float(t.minX) + 0.5f;
        // Match the old serial path bit for bit, including accumulated
        // floating point rounding at newly introduced band boundaries.
        const int origin = preserve ? t.minY : y0;
        const float startY = float(origin) + 0.5f;
        float rowW0 = EdgeFn(t.x1, t.y1, t.x2, t.y2, startX, startY);
        float rowW1 = EdgeFn(t.x2, t.y2, t.x0, t.y0, startX, startY);
        float rowW2 = EdgeFn(t.x0, t.y0, t.x1, t.y1, startX, startY);
        for (int y = origin; y < y0; ++y) {
            rowW0 += t.dy0;
            rowW1 += t.dy1;
            rowW2 += t.dy2;
        }

        const __m128 vDx04 = _mm_set1_ps(t.dx0 * 4.0f);
        const __m128 vDx14 = _mm_set1_ps(t.dx1 * 4.0f);
        const __m128 vDx24 = _mm_set1_ps(t.dx2 * 4.0f);
        const __m128 vIw0  = _mm_set1_ps(t.iw0 * t.invArea);
        const __m128 vIw1  = _mm_set1_ps(t.iw1 * t.invArea);
        const __m128 vIw2  = _mm_set1_ps(t.iw2 * t.invArea);
        const __m128 vO0   = _mm_mul_ps(_mm_set1_ps(t.dx0), vOff);
        const __m128 vO1   = _mm_mul_ps(_mm_set1_ps(t.dx1), vOff);
        const __m128 vO2   = _mm_mul_ps(_mm_set1_ps(t.dx2), vOff);

        for (int py = y0; py <= y1; ++py) {
            float* row = view.invW + py * W;
            int px = t.minX;
            __m128 vw0 = _mm_add_ps(_mm_set1_ps(rowW0), vO0);
            __m128 vw1 = _mm_add_ps(_mm_set1_ps(rowW1), vO1);
            __m128 vw2 = _mm_add_ps(_mm_set1_ps(rowW2), vO2);

            for (; px + 3 <= t.maxX; px += 4) {
                __m128 m = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(vw0, vZero), _mm_cmpge_ps(vw1, vZero)), _mm_cmpge_ps(vw2, vZero));
                __m128 iw  = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vw0, vIw0), _mm_mul_ps(vw1, vIw1)), _mm_mul_ps(vw2, vIw2));
                __m128 cur = _mm_loadu_ps(row + px);
                _mm_storeu_ps(row + px, _mm_max_ps(cur,_mm_and_ps(m,iw)));
                vw0 = _mm_add_ps(vw0, vDx04);
                vw1 = _mm_add_ps(vw1, vDx14);
                vw2 = _mm_add_ps(vw2, vDx24);
            }
            if (px <= t.maxX) {
                float step = float(px - t.minX);
                float w0 = rowW0 + t.dx0 * step;
                float w1 = rowW1 + t.dx1 * step;
                float w2 = rowW2 + t.dx2 * step;
                for (; px <= t.maxX; ++px) {
                    const bool inside = (w0>=0.0f) & (w1>=0.0f) & (w2>=0.0f);
                    const float iw = (w0 * t.iw0 + w1 * t.iw1 + w2 * t.iw2) * t.invArea;
                    row[px] = std::max(row[px],inside ? iw : 0.0f);
                    w0 += t.dx0; w1 += t.dx1; w2 += t.dx2;
                }
            }
            rowW0 += t.dy0;
            rowW1 += t.dy1;
            rowW2 += t.dy2;
        }
      }
    }
}

// Build conservative 4x4 Min-Z mip rows for band [bandY0..bandY1) (bandY0/bandY1 are multiples of 4)
static void BuildMipBand(int bandY0, int bandY1, HiZState& view=g_hiz) {
    const int W    = view.w;
    const int mipW = view.mipW;
    const int my0  = bandY0 >> 2;
    const int my1  = bandY1 >> 2;
    for (int my = my0; my < my1; ++my) {
        const float* r0 = view.invW + (my * 4 + 0) * W;
        const float* r1 = view.invW + (my * 4 + 1) * W;
        const float* r2 = view.invW + (my * 4 + 2) * W;
        const float* r3 = view.invW + (my * 4 + 3) * W;
        float* dst = view.mipMin + my * mipW;
        // Both supported mip widths are multiples of four. Reduce four
        // blocks side by side and write one contiguous 16-byte result.
        auto vertical = [&](int x) {
            const auto a=_mm_min_ps(_mm_loadu_ps(r0+x),_mm_loadu_ps(r1+x));
            const auto b=_mm_min_ps(_mm_loadu_ps(r2+x),_mm_loadu_ps(r3+x));
            return _mm_min_ps(a,b);
        };
        for (int mx = 0; mx < mipW; mx+=4) {
            const int x=mx*4;
            auto a=vertical(x), b=vertical(x+4), c=vertical(x+8), d=vertical(x+12);
            _MM_TRANSPOSE4_PS(a,b,c,d);
            _mm_storeu_ps(dst+mx,_mm_min_ps(_mm_min_ps(a,b),_mm_min_ps(c,d)));
        }
    }
}

// Forward declarations for parallel StaticProp batch job
struct StaticPropWorkItem {
    Vec3  org;
    Vec3  bmin;
    Vec3  bmax;
    float distSq;
};
static std::vector<StaticPropWorkItem> g_spWork;
static propdraw::Backend g_propBackend;
static propdraw::Batch g_propBatch;
// Workers copy opaque handles only. Source owns all pointees until
// DrawStaticProps returns. Each range compacts within its own boundaries.
static std::vector<void*> g_filteredStaticProps;
struct alignas(64) PropDrawRange {
    size_t first, visible, culled;
};
static PropDrawRange g_drawRanges[5];

static size_t FinishPropCommands(unsigned slices) {
    size_t write = 0, culled = 0;
    for (unsigned i=0; i<slices; ++i) {
        const auto& range = g_drawRanges[i];
        if (range.visible && write != range.first) {
            if (g_propBatch.active) g_propBatch.compact(write,range.first,range.visible);
            std::memmove(g_filteredStaticProps.data()+write, g_filteredStaticProps.data()+range.first,
                         range.visible*sizeof(void*));
        }
        write += range.visible;
        culled += range.culled;
    }
    g_filteredStaticProps.resize(write);
    return culled;
}
static TurboPreset g_spJobPreset{};
static inline bool SmallForPreset(const Vec3&,const Vec3&,float,TurboPreset);
static bool                            g_spJobDoHiZ = false;
static bool IsRenderableOccludedByHiZ_Inner(const Vec3& org, const Vec3& bmin, const Vec3& bmax, float distSq);

static void ExecuteHiZSlice(uint32_t sliceIdx, uint32_t totalSlices) {
    int totalMipRows = g_hiz.mipH;
    int my0 = (totalMipRows * int(sliceIdx)) / int(totalSlices);
    int my1 = (totalMipRows * int(sliceIdx + 1)) / int(totalSlices);
    int y0 = my0 * 4;
    int y1 = my1 * 4;
    if (y0 >= y1) return;
    if (g_hiz.useAVX2) RasterizeBand_AVX2(y0, y1, sliceIdx, totalSlices>1);
    else               RasterizeBand_SSE2(y0, y1, sliceIdx, totalSlices>1);
    BuildMipBand(y0, y1);
    // Only this band is complete until the join.
    if (g_models.projectInRaster) g_models.project(sliceIdx,totalSlices);
    if (g_propModels.projectInRaster) ProjectPropSlice(sliceIdx,totalSlices);
    g_models.testBand(sliceIdx,totalSlices,y0,y1);
    g_propModels.testBand(sliceIdx,totalSlices,y0,y1);
}

// Both visibility tests keep everything inside this radius in every preset.
static constexpr float kNearSq = 360.0f*360.0f;
static void ExecuteStaticPropSlice(uint32_t sliceIdx, uint32_t totalSlices) {
    size_t n = g_spWork.size();
    size_t i0 = (n * size_t(sliceIdx)) / size_t(totalSlices);
    size_t i1 = (n * size_t(sliceIdx + 1)) / size_t(totalSlices);
    const bool doHiZ = g_spJobDoHiZ;
    auto& range = g_drawRanges[sliceIdx];
    range = {i0, 0, 0};
    for (size_t i = i0; i < i1; ++i) {
        const StaticPropWorkItem& it = g_spWork[i];
        if (it.distSq < 0) continue;
        bool cull = it.distSq >= kNearSq && (SmallForPreset(it.bmin,it.bmax,it.distSq,g_spJobPreset) ||
                    (doHiZ && IsRenderableOccludedByHiZ_Inner(it.org, it.bmin, it.bmax, it.distSq)));
        if (cull) ++range.culled;
        else {
            const auto out=i0+range.visible++;
            auto* prop=g_filteredStaticProps[i];
            if (g_propBatch.active)
                g_propBatch.emit(out,prop,g_propBatch.snapshots[i]);
            g_filteredStaticProps[out]=prop;
        }
    }
    if (g_propBatch.active && sliceIdx && GetCurrentThreadId()!=frame::owner.load(std::memory_order_relaxed)) {
        frame::workerCommands.fetch_add(unsigned(range.visible),std::memory_order_relaxed);
    }
}

// Persistent zero-alloc worker pool (0 workers on <=3 core CPUs, 2 on 4-5 cores, up to 4 on 6+ cores!)
class RenderJobPool {
public:
    enum JobKind : uint32_t { kNone = 0, kHiZ = 1, kStaticProps = 2, kProject = 3, kMap = 4 };

    void Start(uint32_t numWorkers, DWORD_PTR affinityMask) {
        if (started_.exchange(true, std::memory_order_acq_rel)) return;
        numWorkers = std::min(numWorkers, 4u);
        workerCount_ = numWorkers;
        stop_.store(false, std::memory_order_release);
        if (numWorkers == 0) return;

        TurboLog("Visibility pool | workers=%u affinity=%llX (0=OS)", numWorkers, (unsigned long long)affinityMask);
        try {
            workers_.reserve(numWorkers);
            for (uint32_t i = 0; i < numWorkers; ++i) {
                uint32_t sliceIdx = i + 1; // Slice 0 runs on Main Thread!
                workers_.emplace_back([this, sliceIdx, affinityMask]() {
                    if (affinityMask != 0) SetThreadAffinityMask(GetCurrentThread(), affinityMask);
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                    uint64_t seenGen = 0;
                    for (;;) {
                        uint64_t curGen = jobGen_.load(std::memory_order_acquire);
                        if (curGen == seenGen) {
                            for (int sp = 0; sp < 512; ++sp) {
                                curGen = jobGen_.load(std::memory_order_acquire);
                                if (curGen != seenGen || stop_.load(std::memory_order_relaxed)) break;
                                YieldProcessor();
                            }
                        }
                        if (curGen == seenGen) {
                            sleepingWorkers_.fetch_add(1, std::memory_order_seq_cst);
                            std::unique_lock<std::mutex> lk(mtx_);
                            cv_.wait(lk, [&]() {
                                return jobGen_.load(std::memory_order_seq_cst) != seenGen ||
                                       stop_.load(std::memory_order_acquire);
                            });
                            sleepingWorkers_.fetch_sub(1, std::memory_order_relaxed);
                            curGen = jobGen_.load(std::memory_order_acquire);
                        }
                        if (stop_.load(std::memory_order_acquire)) break;
                        if (curGen == seenGen) continue;
                        seenGen = curGen;

                        if (!TrySlice(curGen,sliceIdx)) continue;
                        // Pick up ranges assigned to late workers. Never touch
                        // their snapshots unless we claimed this exact generation.
                        uint32_t next = sliceIdx;
                        for (unsigned n=1; n<workerCount_; ++n) {
                            next = next==workerCount_ ? 1 : next+1;
                            if (pending_[next].load(std::memory_order_relaxed)==curGen)
                                TrySlice(curGen,next);
                        }
                    }
                });
            }
        } catch (...) {
            Shutdown();
            TurboLog("Visibility pool unavailable, using the calling thread.");
        }
    }

    void RunParallel(JobKind k) {
        if (workerCount_ == 0 || !started_.load(std::memory_order_relaxed)) {
            if (k == kHiZ)              ExecuteHiZSlice(0, 1);
            else if (k == kStaticProps) ExecuteStaticPropSlice(0, 1);
            else if (k == kProject) ProjectSlice(0, 1);
            else if (k == kMap) g_mapTask(g_mapContext, 0, 1);
            return;
        }
        Dispatch(k);
        // Main Thread executes slice 0 immediately in parallel with workers!
        uint32_t tot = workerCount_ + 1;
        if (k == kHiZ)              ExecuteHiZSlice(0, tot);
        else if (k == kStaticProps) ExecuteStaticPropSlice(0, tot);
        else if (k == kProject) ProjectSlice(0, tot);
        else if (k == kMap) g_mapTask(g_mapContext, 0, tot);

        Join();
    }

    // The main thread owns the first range. Publish the remaining
    // snapshots before fetching this range from Source, then join before
    // consuming worker output. Only the caller can dereference handles.
    template<class Capture>
    size_t PrepareProps(size_t n, bool pipeline, Capture capture) {
        g_spJobPreset = g_cfg.preset;
        g_spWork.resize(n);
        g_filteredStaticProps.resize(n);
        if (!pipeline || !workerCount_) {
            capture(0, n);
            RunParallel(kStaticProps);
            return FinishPropCommands(workerCount_ + 1);
        }
        const size_t first = n / (workerCount_ + 1);
        capture(first, n);
        Dispatch(kStaticProps);
        capture(0, first);
        ExecuteStaticPropSlice(0, workerCount_ + 1);
        Join();
        frame::propBatches.fetch_add(1, std::memory_order_relaxed);
        return FinishPropCommands(workerCount_ + 1);
    }

private:
    // A sleeping worker may wake multiple dispatches late. It can claim
    // only its own generation. No reads of job inputs before a successful CAS.
    std::atomic<uint64_t> pending_[5]{};
    bool TrySlice(uint64_t gen, uint32_t index) {
        if (!pending_[index].compare_exchange_strong(gen,0,std::memory_order_acquire,
                                                     std::memory_order_relaxed)) return false;
        const uint32_t total = workerCount_ + 1;
        const auto kind = static_cast<JobKind>(jobKind_.load(std::memory_order_relaxed));
        if (kind == kHiZ) ExecuteHiZSlice(index,total);
        else if (kind == kStaticProps) ExecuteStaticPropSlice(index,total);
        else if (kind == kProject) ProjectSlice(index,total);
        else if (kind == kMap) g_mapTask(g_mapContext,index,total);
        doneCount_.fetch_add(1,std::memory_order_release);
        return kind==kStaticProps || kind==kMap;
    }
    void Dispatch(JobKind k) {
        jobKind_.store(static_cast<uint32_t>(k), std::memory_order_relaxed);
        doneCount_.store(0, std::memory_order_relaxed);
        const uint64_t gen = jobGen_.load(std::memory_order_relaxed)+1;
        for (unsigned i=1;i<=workerCount_;++i) pending_[i].store(gen,std::memory_order_release);
        // Dekker seq_cst fence: store jobGen_ FIRST, then read sleepingWorkers_ -> mathematically impossible to lose wakeup!
        jobGen_.fetch_add(1, std::memory_order_seq_cst);
        if (sleepingWorkers_.load(std::memory_order_seq_cst) > 0) {
            { std::lock_guard<std::mutex> lk(mtx_); }
            cv_.notify_all();
        }

    }

    void Join() {
        // Included in the enclosing project, raster or prop duration.
        frame::Scope join(frame::Join);
        // After its own range, the caller handles work still waiting for a
        // wake-up. A claimed slice always completes on the claiming thread.
        if (doneCount_.load(std::memory_order_acquire) == workerCount_) return;
        const uint64_t gen = jobGen_.load(std::memory_order_relaxed);
        for (unsigned i=workerCount_;i>0;--i)
            if (pending_[i].load(std::memory_order_relaxed)==gen) TrySlice(gen,i);
        while (doneCount_.load(std::memory_order_acquire) < workerCount_) {
            YieldProcessor();
        }
    }

public:
    void Shutdown() {
        if (!started_.exchange(false, std::memory_order_acq_rel)) return;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_.store(true, std::memory_order_release);
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        workers_.clear();
        workerCount_ = 0;
    }

    uint32_t WorkerCount() const { return workerCount_; }

private:
    std::vector<std::thread> workers_;
    std::mutex               mtx_;
    std::condition_variable  cv_;
    std::atomic<uint64_t>    jobGen_{0};
    std::atomic<uint32_t>    jobKind_{0};
    std::atomic<uint32_t>    doneCount_{0};
    std::atomic<uint32_t>    sleepingWorkers_{0};
    std::atomic<bool>        stop_{false};
    std::atomic<bool>        started_{false};
    uint32_t                 workerCount_ = 0;
};

static ProcessStorage<RenderJobPool> g_jobPoolStorage;
static auto& g_jobPool = g_jobPoolStorage.get();
static inline bool SmallForPreset(const Vec3& bmin, const Vec3& bmax, float distSq, TurboPreset preset) {
    if (preset == TurboPreset::Quality) return false;
    float minDistSq = 1400.0f * 1400.0f;
    float maxRadSq  = 42.0f * 42.0f;
    float ratioSq   = 0.0028f * 0.0028f; // Custom: < ~3px @ 1080p, tiny props only
    if (preset == TurboPreset::Balanced) {
        minDistSq = 1000.0f * 1000.0f;
        maxRadSq  = 56.0f * 56.0f;
        ratioSq   = 0.0055f * 0.0055f;   // Balanced: < ~6px
    } else if (preset == TurboPreset::MaxFPS) {
        minDistSq = 800.0f * 800.0f;
        maxRadSq  = 68.0f * 68.0f;
        ratioSq   = 0.0095f * 0.0095f;   // MaxFPS: < ~10px
    } else if (preset == TurboPreset::Extreme) {
        minDistSq = 550.0f * 550.0f;
        maxRadSq  = 96.0f * 96.0f;
        ratioSq   = 0.0170f * 0.0170f;   // Extreme: < ~18px
    }

    if (distSq < minDistSq) return false;
    float sx = (bmax.x - bmin.x) * 0.5f;
    float sy = (bmax.y - bmin.y) * 0.5f;
    float sz = (bmax.z - bmin.z) * 0.5f;
    float radSq = sx * sx + sy * sy + sz * sz;
    if (radSq <= 0.1f || radSq > maxRadSq) return false;
    return radSq < (ratioSq * distSq);
}
#include "prop_prepass.h"
#include "depth_worker.h"
static ProcessStorage<DepthWorker> g_depthStorage;
static auto& g_depth = g_depthStorage.get();

template<class Task>
static void RunMapTask(bool parallel, const Task& task) {
    if (!parallel || !g_jobPool.WorkerCount()) {
        task(0, 1);
        return;
    }
    g_mapContext = &task;
    g_mapTask = [](const void* context, unsigned slice, unsigned total) {
        (*static_cast<const Task*>(context))(slice, total);
    };
    g_jobPool.RunParallel(RenderJobPool::kMap);
    g_mapTask = nullptr;
    g_mapContext = nullptr;
}

static void RasterizeHiZFrame(const VMatrix& mat) {
    const auto& cfg = g_cfg;
    if (!ValidProjection(mat)) {
        g_hiz.frameValid=false;
        g_camClipRowValid.store(false,std::memory_order_relaxed);
        return;
    }
    g_hiz.mat = mat;
    g_camClipRowW[0] = mat.m[3][0];
    g_camClipRowW[1] = mat.m[3][1];
    g_camClipRowW[2] = mat.m[3][2];
    g_camClipRowW[3] = mat.m[3][3];
    g_camClipRowValid.store(true, std::memory_order_release);
    if (cfg.parallel_scene && frame::mode() && g_jobPool.WorkerCount() &&
        cfg.enable_hiz_occlusion && g_hiz.mapLoaded) {
        g_propModels.advance();
        g_propModels.collect = cfg.enable_staticprop_cull;
        g_models.advance();
        g_models.collect = true;
    } else {
        g_models.clear();
        g_propModels.clear();
    }

    if (cfg.enable_hiz_occlusion && g_hiz.mapLoaded) {
        // Skip full software rasterization when camera matrix is unchanged!
        if (g_hiz.hasRasterMat && std::memcmp(&g_hiz.lastRasterMat, &mat, sizeof(VMatrix)) == 0) {
            g_hiz.frameValid = true;
            return;
        }
        ++g_models.matrixId;
        ++g_propModels.matrixId;
        g_hiz.lastRasterMat = mat;
        g_hiz.hasRasterMat  = true;

        const bool early = cfg.parallel_scene && frame::mode()==1 &&
            GetCurrentThreadId()==frame::owner.load(std::memory_order_relaxed);
        if (early && g_depth.consume(g_hiz,g_mapGeneration,g_jobPool.WorkerCount())) {
            g_hiz.frameValid=true;
            return;
        }
        frame::Scope project(frame::Project);
        const auto mode = cfg.parallel_scene ? frame::mode() : 0;
        // During a late raster we can still reuse the immutable projection.
        const bool projected = early && g_depth.copyProjection(g_hiz,g_mapGeneration,
            g_jobPool.WorkerCount(),g_projected[0]);
        const bool eligible = !projected && mode && g_jobPool.WorkerCount() && g_hiz.tris.size() >= 2048;
        const bool usePool = eligible && (mode == 2 || g_projectionPolicy.choose());
        const auto start = eligible && mode == 1 ? frame::now() : 0;
        g_projectedCount = usePool ? g_jobPool.WorkerCount() + 1 : 1;
        // Piggyback on projection: no additional wakeup or frame barrier.
        g_models.prepared = usePool && g_models.collect && g_models.size >= 64;
        const bool propsReady = g_propModels.collect && g_propModels.size >= 48;
        g_propModels.prepared = usePool && propsReady;
        if (usePool) g_jobPool.RunParallel(RenderJobPool::kProject);
        else if (!projected) ProjectSlice(0, 1);
        if (start) g_projectionPolicy.record(usePool, frame::now() - start);
        size_t visible = 0;
        uint64_t pixels = 0;
        for (unsigned i = 0; i < g_projectedCount; ++i) {
            visible += g_projected[i].tris.size();
            pixels += g_projected[i].pixels;
        }
        if (usePool) frame::parallelFrames.fetch_add(1, std::memory_order_relaxed);
        project.finish();
        frame::Scope raster(frame::Raster);
        // Legacy multi-band draws keep their exact original edge origins.
        const bool legacy = cfg.parallel_scene && visible >= 1400 && g_jobPool.WorkerCount();
        const bool candidate = !legacy && mode && g_jobPool.WorkerCount() && pixels >= 24000;
        auto& policy = g_bandPolicy[pixels < 60000 ? 0 : pixels < 150000 ? 1 : 2];
        const bool extra = candidate && (mode == 2 || policy.choose());
        const auto bandStart = candidate && mode == 1 ? frame::now() : 0;
        g_preserveSerialEdges = extra;
        g_models.projectInRaster = !usePool && (legacy || extra) && g_models.collect && g_models.size >= 64;
        if (g_models.projectInRaster) g_models.prepared = true;
        g_propModels.projectInRaster = !usePool && (legacy || extra) && propsReady;
        if (g_propModels.projectInRaster) g_propModels.prepared = true;
        if (legacy || extra) {
            BinScreenTriangles(g_jobPool.WorkerCount()+1);
            g_jobPool.RunParallel(RenderJobPool::kHiZ);
            frame::bandFrames.fetch_add(1, std::memory_order_relaxed);
        } else {
            ExecuteHiZSlice(0, 1);
        }
        if (bandStart) policy.record(extra, frame::now()-bandStart);
    } else {
        g_hiz.hasRasterMat = false;
        // Bounds-only views never read depth. Leave the inactive buffers untouched.
    }
    g_hiz.frameValid = true;
}

static bool IsRenderableOccludedByHiZ_Inner(const Vec3& org, const Vec3& bmin, const Vec3& bmax, float distSq) {
    if (distSq < kNearSq) return false;
    ProjectedBox box;
    return ProjectModelBox(org,bmin,bmax,box) && TestModelBox(box);
}

static bool TestCandidate(ModelCandidates& list, unsigned key, const Vec3& org,
                          const Vec3& lo, const Vec3& hi) {
    ProjectedBox box;
    if (!list.lookup(key,org,lo,hi,box)) return false;
    auto& item = list.items[key];
    if (!item.tested) {
        item.hidden = TestModelBox(box);
        item.tested = true;
    }
    return item.hidden;
}

static bool IsEntityOccludedByHiZ(void* renderable, bool allowSmallCull, bool& outSmallCulled) {
    const auto& cfg = g_cfg;
    outSmallCulled = false;
    if (!g_hiz.frameValid || !g_pEngineClient) return false;

    // 100% view-pass guard: if current WorldToScreenMatrix differs (water reflection/mirror/skybox), NEVER cull!
    const VMatrix& curMat = EngWorldToScreen();
    if (std::memcmp(&curMat, &g_hiz.mat, sizeof(VMatrix)) != 0) return false;

    const Vec3& org = RenderableGetOrigin(renderable);
    float dx = org.x - g_camOrigin.x;
    float dy = org.y - g_camOrigin.y;
    float dz = org.z - g_camOrigin.z;
    float distSq = dx * dx + dy * dy + dz * dz;

    if (distSq < kNearSq) return false;
    Vec3 bmin{}, bmax{};
    RenderableGetBounds(renderable, bmin, bmax);

    if (allowSmallCull && cfg.enable_staticprop_cull && SmallForPreset(bmin,bmax,distSq,cfg.preset)) {
        outSmallCulled = true;
        return true;
    }
    if (!cfg.enable_hiz_occlusion || !g_hiz.mapLoaded || !g_hiz.hasRasterMat) return false;

    // Require valid non-degenerate bounds so custom Lua entities with empty bounds are NEVER falsely culled
    if (!allowSmallCull && (bmax.x - bmin.x) <= 1.0f && (bmax.y - bmin.y) <= 1.0f && (bmax.z - bmin.z) <= 1.0f) {
        return false;
    }
    if (g_models.collect) {
        const size_t id = reinterpret_cast<uintptr_t>(renderable) >> 3;
        const unsigned key = unsigned((id ^ (id >> 12)) & (ModelCandidates::capacity-1));
        return TestCandidate(g_models,key,org,bmin,bmax);
    }
    return IsRenderableOccludedByHiZ_Inner(org, bmin, bmax, distSq);
}

using FnDrawModel = int (*)(void* renderable, int flags);
static FnDrawModel g_origDrawModel        = nullptr;
static FnDrawModel g_origSentAnimDraw     = nullptr;
static FnDrawModel g_origSentAiDraw       = nullptr;
static FnDrawModel g_origNextBotDraw      = nullptr;
static FnDrawModel g_origPlayerDraw       = nullptr;

static inline bool TryCullDrawModel(void* renderable, int flags, bool allowSmallCull, bool isSentOrPlayer) {
    const auto& cfg = g_cfg;
    if (!OptimizeScene(cfg) || !(cfg.enable_hiz_occlusion || (allowSmallCull && cfg.enable_staticprop_cull)) ||
        !renderable || (flags & 1) == 0 || (flags & 0x48000000) != 0) {
        return false;
    }
    // Lazy-rasterize Hi-Z on the VERY FIRST main-view DrawModel call of this frame so
    // WorldToScreenMatrix() is 100% the current frame's exact main camera matrix (zero 1-frame lag!).
    if (g_hiz.needsRaster && g_pEngineClient) {
        g_hiz.needsRaster = false;
        RasterizeHiZFrame(EngWorldToScreen());
    }
    if (g_hiz.frameValid && renderable != g_localRenderable.load(std::memory_order_relaxed)) {
        bool smallCulled = false;
        if (IsEntityOccludedByHiZ(renderable, allowSmallCull, smallCulled)) {
            if (smallCulled) {
                g_stats.small_models_culled.fetch_add(1, std::memory_order_relaxed);
            } else {
                g_stats.hiz_culled_models.fetch_add(1, std::memory_order_relaxed);
                if (isSentOrPlayer) g_stats.sent_hiz_culled.fetch_add(1, std::memory_order_relaxed);
                MarkRenderableHiZCulled(renderable, g_renderFrame.load(std::memory_order_relaxed));
            }
            return true;
        }
        // Visible this frame -> immediately clear behind-wall bit so Bones/Anim/Interp resume full speed on frame 1!
        ClearRenderableHiZCulled(renderable);
    }
    return false;
}

static int Hook_DrawModel(void* renderable, int flags) {
    frame::PassTimer timing(frame::Model);
    if (TryCullDrawModel(renderable, flags, true, false)) return 0;
    return g_origDrawModel(renderable, flags);
}

static int Hook_SentAnimDrawModel(void* renderable, int flags) {
    frame::PassTimer timing(frame::Scripted);
    if (TryCullDrawModel(renderable, flags, false, true)) return 0;
    return g_origSentAnimDraw(renderable, flags);
}

static int Hook_SentAiDrawModel(void* renderable, int flags) {
    frame::PassTimer timing(frame::Scripted);
    if (TryCullDrawModel(renderable, flags, false, true)) return 0;
    return g_origSentAiDraw(renderable, flags);
}

static int Hook_NextBotDrawModel(void* renderable, int flags) {
    frame::PassTimer timing(frame::Scripted);
    if (TryCullDrawModel(renderable, flags, false, true)) return 0;
    return g_origNextBotDraw(renderable, flags);
}

static int Hook_PlayerDrawModel(void* renderable, int flags) {
    frame::PassTimer timing(frame::Player);
    if (TryCullDrawModel(renderable, flags, false, true)) return 0;
    return g_origPlayerDraw(renderable, flags);
}

// ---------------------------------------------------------------------------
// 2b. v3.6 StaticPropMgrClient004::DrawStaticProps (engine.dll vt[13])
//     Extends BSP Hi-Z + Screen-Size Culler to ALL 1,500-4,000 map static props!
//     Zero heap allocations per frame, 100% WorldToScreenMatrix view-pass guarded.
// ---------------------------------------------------------------------------
using FnDrawStaticProps = void (*)(void* self, void** pProps, int count, bool bShadowDepth, bool bWireframe);
static FnDrawStaticProps g_origDrawStaticProps = nullptr;
static std::atomic<bool> g_staticPropHooked{false};

static void Hook_DrawStaticProps(void* self, void** pProps, int count, bool bShadowDepth, bool bWireframe) {
    const auto& cfg = g_cfg;
    static thread_local bool drawing=false;
    const auto owner=frame::owner.load(std::memory_order_relaxed);
    if (drawing || !OptimizeScene(cfg) ||
        !cfg.enable_staticprop_cull || bShadowDepth || bWireframe || !pProps || count <= 0 || !g_pEngineClient) {
        frame::PassTimer timing(frame::StaticDraw);
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    drawing=true;
    struct ResetBatch {
        bool& flag;
        ~ResetBatch() { g_propBatch.active=false; flag=false; }
    } reset{drawing};

    if (g_hiz.needsRaster) {
        g_hiz.needsRaster = false;
        RasterizeHiZFrame(EngWorldToScreen());
    }

    if (!g_hiz.frameValid) {
        frame::PassTimer timing(frame::StaticDraw);
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    // 100% view-pass guard ONCE for the entire batch (water/mirror/skybox never culled!)
    const VMatrix& curMat = EngWorldToScreen();
    if (std::memcmp(&curMat, &g_hiz.mat, sizeof(VMatrix)) != 0) {
        frame::PassTimer timing(frame::StaticDraw);
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    frame::Scope props(frame::Props);
    g_filteredStaticProps.clear();
    if (g_filteredStaticProps.capacity() < static_cast<size_t>(count)) {
        g_filteredStaticProps.reserve(static_cast<size_t>(count));
    }

    uint64_t culled = 0;
    const bool doHiZ = cfg.enable_hiz_occlusion && g_hiz.mapLoaded && g_hiz.hasRasterMat;
    const bool prepare = cfg.parallel_scene && frame::mode();
    // Only replace the native array builder, never the model renderer.
    // Validate the full batch before publishing any work to the pool.
    if (prepare && owner && cfg.native_prop_commands && g_propBackend.eligible(count)) {
        g_propBatch.active=true;
        for (int i=0;i<count;++i) {
            if (!g_propBackend.accepts(pProps[i])) {
                g_propBatch.active=false;
                break;
            }
        }
    }
    // The client submits groups in chunks of at most 512. Do not wake
    // and join a pool for the usual smaller batches. The depth job can
    // have the exact command list ready by the time this call arrives.
    PropPrepass::Packet* packet=nullptr;
    if (g_propBatch.active && doHiZ && frame::mode()==1 && count>=32 && count<=512) {
        packet=g_depth.remember(pProps,unsigned(count),g_renderFrame.load(std::memory_order_relaxed));
        if (packet) {
            if (auto* ready=g_depth.commands(*packet,g_hiz,g_mapGeneration,g_jobPool.WorkerCount())) {
                const unsigned n=ready->visible;
                g_stats.staticprops_culled.fetch_add(unsigned(count)-n,std::memory_order_relaxed);
                frame::packetHits.fetch_add(1,std::memory_order_relaxed);
                frame::nativeCommands.fetch_add(n,std::memory_order_relaxed);
                frame::workerCommands.fetch_add(n,std::memory_order_relaxed);
                props.finish();
                if (n) {
                    // Keep the published result immutable even if the renderer
                    // writes back scratch values or starts a nested view.
                    std::memcpy(g_propBatch.commands,ready->output,n*sizeof(propdraw::Command));
                    frame::PassTimer timing(frame::StaticDraw);
                    g_propBackend.submit(g_propBackend.renderer,g_propBatch.commands,int(n),false);
                }
                return;
            }
        }
    }
    const int threshold = doHiZ ? 512 : 1024;
    if (prepare && count >= threshold && g_jobPool.WorkerCount() > 0) {
        // Extract origin/bounds on Main Thread (0 engine.dll calls from workers!), cull across P-cores in parallel!
        g_spJobDoHiZ = doHiZ;
        const bool pipeline = frame::pipeline.load(std::memory_order_relaxed);
        culled = g_jobPool.PrepareProps(count, pipeline, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) {
                void* prop = pProps[i];
                g_filteredStaticProps[i] = prop;
                if (!prop) {
                    g_spWork[i].distSq = -1.0f;
                    continue;
                }
                if (g_propBatch.active) g_propBatch.snapshots[i]=packet ? packet->items[i].material : propdraw::capture(prop);
                const Vec3& org = RenderableGetOrigin(prop);
                float dx = org.x - g_camOrigin.x;
                float dy = org.y - g_camOrigin.y;
                float dz = org.z - g_camOrigin.z;
                StaticPropWorkItem& it = g_spWork[i];
                it.org    = org;
                it.distSq = dx * dx + dy * dy + dz * dz;
                if (it.distSq >= kNearSq) RenderableGetBounds(prop, it.bmin, it.bmax);
            }
        });
    } else {
        auto append=[&](void* prop,int i) {
            if (g_propBatch.active)
                g_propBatch.emit(g_filteredStaticProps.size(),prop,packet ? packet->items[i].material : propdraw::capture(prop));
            g_filteredStaticProps.push_back(prop);
        };
        for (int i = 0; i < count; ++i) {
            void* prop = pProps[i];
            if (!prop) continue;

            const Vec3& org = packet ? packet->items[i].origin : RenderableGetOrigin(prop);
            float dx = org.x - g_camOrigin.x;
            float dy = org.y - g_camOrigin.y;
            float dz = org.z - g_camOrigin.z;
            float distSq = dx * dx + dy * dy + dz * dz;

            if (distSq < kNearSq) {
                append(prop,i);
                continue;
            }
            Vec3 bmin{}, bmax{};
            if (packet) { bmin=packet->items[i].lo; bmax=packet->items[i].hi; }
            else RenderableGetBounds(prop, bmin, bmax);

            bool reject = SmallForPreset(bmin,bmax,distSq,cfg.preset);
            if (!reject && doHiZ && prepare && g_propModels.collect) {
                const auto id = reinterpret_cast<uintptr_t>(prop) >> 3;
                const unsigned key = (id ^ (id >> 12)) & (ModelCandidates::capacity-1);
                reject = TestCandidate(g_propModels,key,org,bmin,bmax);
            } else if (!reject && doHiZ) {
                reject = IsRenderableOccludedByHiZ_Inner(org,bmin,bmax,distSq);
            }
            if (reject) {
                ++culled;
                continue;
            }
            append(prop,i);
        }
    }

    if (culled > 0) {
        g_stats.staticprops_culled.fetch_add(culled, std::memory_order_relaxed);
    }
    if (g_filteredStaticProps.empty()) return;

    props.finish();
    frame::PassTimer timing(frame::StaticDraw);
    if (g_propBatch.active) {
        // Null model records are omitted by Source. Leave the entire call
        // to the manager if any slot is still waiting for a model.
        const auto n=g_filteredStaticProps.size();
        size_t i=0;
        while (i<n && g_propBatch.commands[i].model) ++i;
        if (i==n) {
            frame::nativeCommands.fetch_add(unsigned(n),std::memory_order_relaxed);
            g_propBackend.submit(g_propBackend.renderer,g_propBatch.commands,int(n),false);
            return;
        }
    }
    g_origDrawStaticProps(self, g_filteredStaticProps.data(),
                          static_cast<int>(g_filteredStaticProps.size()),
                          bShadowDepth, bWireframe);
}

// ---------------------------------------------------------------------------
// 2c. v4.1 CNewParticleEffect::IClientRenderable::DrawModel (voff=16, vt[10])
//     Behind-Camera Frustum + Distance + BSP Hi-Z Particle System Culler
// ---------------------------------------------------------------------------
static FnDrawModel       g_origParticleDrawModel = nullptr;
static std::atomic<bool> g_particleHooked{false};

static int Hook_ParticleDrawModel(void* renderable, int flags) {
    const auto& cfg = g_cfg;
    frame::PassTimer timing(frame::Particle);
    if (OptimizeScene(cfg) && cfg.enable_particle_cull && renderable && g_camValid.load(std::memory_order_relaxed)) {
        if (g_hiz.needsRaster && g_pEngineClient) {
            g_hiz.needsRaster = false;
            RasterizeHiZFrame(EngWorldToScreen());
        }
        if (g_hiz.frameValid && g_pEngineClient) {
            const VMatrix& curMat = EngWorldToScreen();
            if (std::memcmp(&curMat, &g_hiz.mat, sizeof(VMatrix)) == 0) {
                const Vec3& org = RenderableGetOrigin(renderable);
                float dx = org.x - g_camOrigin.x;
                float dy = org.y - g_camOrigin.y;
                float dz = org.z - g_camOrigin.z;
                float distSq = dx * dx + dy * dy + dz * dz;

                Vec3 bmin{}, bmax{};
                RenderableGetBounds(renderable, bmin, bmax);
                float ex = (bmax.x > bmin.x) ? (bmax.x - bmin.x) * 0.5f : 64.0f;
                float ey = (bmax.y > bmin.y) ? (bmax.y - bmin.y) * 0.5f : 64.0f;
                float ez = (bmax.z > bmin.z) ? (bmax.z - bmin.z) * 0.5f : 64.0f;
                float rad = std::clamp(std::sqrt(ex * ex + ey * ey + ez * ez), 32.0f, 384.0f);
                float safeClose = 320.0f + rad;

                if (distSq > safeClose * safeClose) {
                    float maxDist = 3200.0f;
                    if (cfg.preset == TurboPreset::Balanced)     maxDist = 2400.0f;
                    else if (cfg.preset == TurboPreset::MaxFPS)  maxDist = 1600.0f;
                    else if (cfg.preset == TurboPreset::Extreme) maxDist = 1100.0f;

                    bool cull = (distSq > (maxDist * maxDist));
                    if (!cull && g_camClipRowValid.load(std::memory_order_acquire)) {
                        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
                        if (clipW < -(rad + 48.0f)) {
                            cull = true;
                        }
                    }
                    if (!cull && cfg.enable_hiz_occlusion && g_hiz.mapLoaded && g_hiz.hasRasterMat &&
                        IsRenderableOccludedByHiZ_Inner(org, bmin, bmax, distSq)) {
                        cull = true;
                    }
                    if (cull) {
                        g_stats.particles_culled.fetch_add(1, std::memory_order_relaxed);
                        return 0;
                    }
                }
            }
        }
    }
    return g_origParticleDrawModel(renderable, flags);
}

// ---------------------------------------------------------------------------
// 2d. v4.1 Behind-Camera & Far C_BaseEntity / C_BaseAnimating::Interpolate
//     Throttle (voff=0, vt[100]): phase-staggered zero-alloc cadence reduction
//     for off-screen & distant props/printers/doors (never throttles LocalPlayer
//     or anything within 700u in front of camera!).
// ---------------------------------------------------------------------------
// Pass double in xmm1 so all 64 bits of xmm1 forward 1:1 with zero float/double conversion!
using FnInterpolate = bool (*)(void* ent, double currentTimeRaw);
static FnInterpolate g_origBaseEntInterp  = nullptr;
static FnInterpolate g_origBaseAnimInterp = nullptr;

static inline bool ShouldThrottleInterpolate(void* ent) {
    const auto& cfg = g_cfg;
    if (!OptimizeScene(cfg) || !cfg.enable_interp_throttle || !ent || !g_camValid.load(std::memory_order_relaxed)) {
        return false;
    }
    void* rend = reinterpret_cast<uint8_t*>(ent) + 8;
    if (rend == g_localRenderable.load(std::memory_order_relaxed)) {
        return false;
    }

    const Vec3& org = RenderableGetOrigin(rend);
    float dx = org.x - g_camOrigin.x;
    float dy = org.y - g_camOrigin.y;
    float dz = org.z - g_camOrigin.z;
    float distSq = dx * dx + dy * dy + dz * dz;

    if (distSq < (250.0f * 250.0f)) {
        return false; // Viewmodels, weapons, close entities always 100% full rate
    }

    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
    bool behindWall = WasRecentlyHiZCulled(rend, curFrame);

    bool behindCam = false;
    if (!behindWall && g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -32.0f) {
            behindCam = true;
        }
    }

    uint64_t interval = 1ULL;
    if (behindWall) {
        interval = 6ULL;
    } else if (behindCam) {
        interval = (cfg.preset == TurboPreset::Extreme) ? 6ULL : 4ULL;
    } else {
        float farDist = (cfg.preset == TurboPreset::MaxFPS || cfg.preset == TurboPreset::Extreme)
                        ? 1200.0f : 1600.0f;
        if (distSq < (farDist * farDist)) {
            return false;
        }
        if ((cfg.preset == TurboPreset::MaxFPS || cfg.preset == TurboPreset::Extreme) &&
            distSq >= (2200.0f * 2200.0f)) {
            interval = 4ULL;
        } else {
            interval = 2ULL;
        }
    }

    if (((curFrame + HashPtr(ent)) % interval) != 0ULL) {
        g_stats.interp_throttled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static bool Hook_BaseEntInterpolate(void* ent, double currentTimeRaw) {
    frame::PassTimer timing(frame::Interpolation);
    if (ShouldThrottleInterpolate(ent)) {
        return true; // Return true so entity stays registered in InterpolateList!
    }
    return g_origBaseEntInterp(ent, currentTimeRaw);
}

static bool Hook_BaseAnimInterpolate(void* ent, double currentTimeRaw) {
    frame::PassTimer timing(frame::Interpolation);
    if (ShouldThrottleInterpolate(ent)) {
        return true;
    }
    return g_origBaseAnimInterp(ent, currentTimeRaw);
}

// ---------------------------------------------------------------------------
// 2e. v5.2 C_BaseAnimating / C_GMOD_Player::UpdateClientSideAnimation Throttle
//     (voff=0, vt[236] — verified 9.8% of Main Thread on crowded DarkRP!)
//     StudioFrameAdvance uses curtime-delta, so skipping offscreen/distant ticks
//     keeps 100% accurate playback speed with zero T-pose or visual loss!
// ---------------------------------------------------------------------------
using FnUpdateClientSideAnim = void (*)(void* ent);
static FnUpdateClientSideAnim g_origBaseAnimUCSA = nullptr;
static FnUpdateClientSideAnim g_origGmodPlyUCSA  = nullptr;
static FnUpdateClientSideAnim g_origHl2mpPlyUCSA = nullptr;
static FnUpdateClientSideAnim g_origNextBotUCSA  = nullptr;

static inline bool ShouldThrottleClientAnim(void* ent) {
    const auto& cfg = g_cfg;
    if (!OptimizeScene(cfg) || (!cfg.enable_bone_cache && !cfg.enable_interp_throttle) || !ent || !g_camValid.load(std::memory_order_relaxed)) {
        return false;
    }
    void* rend = reinterpret_cast<uint8_t*>(ent) + 8;
    if (rend == g_localRenderable.load(std::memory_order_relaxed)) {
        return false; // NEVER throttle LocalPlayer!
    }

    const Vec3& org = RenderableGetOrigin(rend);
    float dx = org.x - g_camOrigin.x;
    float dy = org.y - g_camOrigin.y;
    float dz = org.z - g_camOrigin.z;
    float distSq = dx * dx + dy * dy + dz * dz;

    if (distSq < (250.0f * 250.0f)) {
        return false; // Viewmodels, nearby players & weapons always 100% full rate
    }

    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
    if (distSq >= 450.0f*450.0f && g_poseStorage &&
        GetCurrentThreadId()==frame::owner.load(std::memory_order_relaxed)) {
        PreparePose(rend,org,curFrame);
        g_poses.publishAnimation(curFrame);
    }
    bool behindWall = WasRecentlyHiZCulled(rend, curFrame);

    bool behindCam = false;
    if (!behindWall && g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -48.0f) {
            behindCam = true;
        }
    }

    uint64_t interval = 1ULL;
    if (behindWall) {
        interval = (cfg.preset == TurboPreset::Extreme) ? 10ULL : 8ULL;
    } else if (behindCam) {
        interval = (cfg.preset == TurboPreset::Extreme) ? 8ULL : 6ULL;
    } else {
        float nearDist = (cfg.preset == TurboPreset::MaxFPS || cfg.preset == TurboPreset::Extreme)
                         ? 500.0f : 700.0f;
        if (distSq < (nearDist * nearDist)) {
            return false; // Close & visible: always 100% full rate!
        }
        if (distSq >= (1400.0f * 1400.0f)) {
            interval = (cfg.preset == TurboPreset::Extreme) ? 6ULL : 4ULL;
        } else {
            interval = 2ULL;
        }
    }

    if (((curFrame + HashPtr(ent)) % interval) != 0ULL) {
        g_stats.anim_throttled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static void Hook_BaseAnimUCSA(void* ent) {
    frame::PassTimer timing(frame::Animation);
    if (ShouldThrottleClientAnim(ent)) return;
    g_origBaseAnimUCSA(ent);
}

static void Hook_GmodPlyUCSA(void* ent) {
    frame::PassTimer timing(frame::Animation);
    if (ShouldThrottleClientAnim(ent)) return;
    g_origGmodPlyUCSA(ent);
}

static void Hook_Hl2mpPlyUCSA(void* ent) {
    frame::PassTimer timing(frame::Animation);
    if (ShouldThrottleClientAnim(ent)) return;
    g_origHl2mpPlyUCSA(ent);
}

static void Hook_NextBotUCSA(void* ent) {
    frame::PassTimer timing(frame::Animation);
    if (ShouldThrottleClientAnim(ent)) return;
    g_origNextBotUCSA(ent);
}

// ---------------------------------------------------------------------------
// 2f. v5.2 Safe CLIENT_THINK_ALWAYS Throttle for Distant Scripted Entities
//     (IClientThinkable voff=24, vt[1] — C_SENT_anim / C_SENT_AI / C_LuaNextBot / C_SENT_point)
//     Uses consecutive-frame detection (consec >= 4) so one-shot scheduled SetNextClientThink()
//     entities are NEVER skipped! Never hooks players or vehicles!
// ---------------------------------------------------------------------------
using FnClientThink = void (*)(void* thinkable);
static FnClientThink g_origSentAnimThink  = nullptr;
static FnClientThink g_origSentAiThink    = nullptr;
static FnClientThink g_origNextBotThink   = nullptr;
static FnClientThink g_origSentPointThink = nullptr;

static constexpr size_t kThinkTrackSlots = 1024; // power of 2
struct ThinkTrackEntry {
    void*    ptr      = nullptr;
    uint64_t lastPass = 0;
    uint8_t  consec   = 0;
};
static ThinkTrackEntry g_thinkTrack[kThinkTrackSlots];
static uint64_t        g_thinkPassFrame = 0;
static uint64_t        g_thinkPassId    = 0;

static inline bool ShouldThrottleSentThink(void* thinkable, bool isPointEntity) {
    const auto& cfg = g_cfg;
    if (!OptimizeScene(cfg) || !cfg.enable_interp_throttle || !thinkable || !g_camValid.load(std::memory_order_relaxed)) {
        return false;
    }
    // Verified MI layout: IClientRenderable is at +8, IClientThinkable is at +24 -> delta = -16
    void* rend = reinterpret_cast<uint8_t*>(thinkable) - 16;
    if (rend == g_localRenderable.load(std::memory_order_relaxed)) {
        return false;
    }

    // Track logical PerformThinkFunctions pass ID (immune to FPS > server tickrate!)
    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
    if (curFrame != g_thinkPassFrame) {
        g_thinkPassFrame = curFrame;
        ++g_thinkPassId;
    }
    const uint64_t pass = g_thinkPassId;

    size_t idx = (reinterpret_cast<uintptr_t>(thinkable) >> 4);
    idx ^= idx >> 16;
    idx = (idx * 0x45d9f3bU) & (kThinkTrackSlots - 1);
    ThinkTrackEntry& slot = g_thinkTrack[idx];

    if (slot.ptr == thinkable) {
        if (pass == slot.lastPass) {
            return false; // Extra intra-frame tick -> never skip
        }
        if (pass == slot.lastPass + 1ULL) {
            if (slot.consec < 10) ++slot.consec;
        } else {
            // Missed a PerformThinkFunctions pass -> scheduled SetNextClientThink timer! NEVER skip!
            slot.consec   = 1;
            slot.lastPass = pass;
            return false;
        }
        slot.lastPass = pass;
    } else {
        slot.ptr      = thinkable;
        slot.lastPass = pass;
        slot.consec   = 1;
        return false;
    }

    if (slot.consec < 4) {
        return false; // Wait for 4 consecutive think passes to prove CLIENT_THINK_ALWAYS
    }

    const Vec3& org = RenderableGetOrigin(rend);
    // Global map-controller C_SENT_point entities often sit at world origin (0,0,0) -> never throttle!
    if (isPointEntity && std::fabs(org.x) < 1.0f && std::fabs(org.y) < 1.0f && std::fabs(org.z) < 1.0f) {
        return false;
    }

    float dx = org.x - g_camOrigin.x;
    float dy = org.y - g_camOrigin.y;
    float dz = org.z - g_camOrigin.z;
    float distSq = dx * dx + dy * dy + dz * dz;

    if (distSq < (350.0f * 350.0f)) {
        return false; // Close SENTs always 100% full rate
    }

    bool behindWall = WasRecentlyHiZCulled(rend, curFrame);
    bool behindCam = false;
    if (!behindWall && g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -48.0f) {
            behindCam = true;
        }
    }

    uint64_t interval = 1ULL;
    if (behindWall) {
        interval = 6ULL;
    } else if (behindCam) {
        interval = (cfg.preset == TurboPreset::Extreme) ? 6ULL : 4ULL;
    } else {
        float farDist = (cfg.preset == TurboPreset::MaxFPS || cfg.preset == TurboPreset::Extreme)
                        ? 850.0f : 1100.0f;
        if (distSq < (farDist * farDist)) {
            return false;
        }
        interval = (cfg.preset == TurboPreset::Extreme) ? 4ULL : 3ULL;
    }

    if (((pass + idx) % interval) != 0ULL) {
        g_stats.think_throttled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static void Hook_SentAnimClientThink(void* thinkable) {
    frame::PassTimer timing(frame::Think);
    if (ShouldThrottleSentThink(thinkable, false)) return;
    g_origSentAnimThink(thinkable);
}

static void Hook_SentAiClientThink(void* thinkable) {
    frame::PassTimer timing(frame::Think);
    if (ShouldThrottleSentThink(thinkable, false)) return;
    g_origSentAiThink(thinkable);
}

static void Hook_NextBotClientThink(void* thinkable) {
    frame::PassTimer timing(frame::Think);
    if (ShouldThrottleSentThink(thinkable, false)) return;
    g_origNextBotThink(thinkable);
}

static void Hook_SentPointClientThink(void* thinkable) {
    frame::PassTimer timing(frame::Think);
    if (ShouldThrottleSentThink(thinkable, true)) return;
    g_origSentPointThink(thinkable);
}

// ---------------------------------------------------------------------------
// 3. CClientShadowMgr Hooks:
//    - PreRender (vt[14]): Updates per-frame camera + arms BSP Hi-Z raster ONCE per frame
//    - ComputeShadowTextures (vt[27]): Optional shadow throttling for Custom only.
// ---------------------------------------------------------------------------
using FnShadowPreRender   = void (*)(void* self);
using FnComputeShadows    = void (*)(void* self, const void* pView, int leafCount, void* pLeafList);

static FnShadowPreRender g_origShadowPreRender = nullptr;
static FnComputeShadows  g_origComputeShadows  = nullptr;
static uint64_t          g_lastShadowUpdateFrame = 0;
static Vec3              g_lastShadowCamOrg{};

// Quality only observes world entry. Never start workers or load occlusion
// data when a running Quality session requests a different profile.
static bool ObserveOnly(const TurboConfig& cfg) {
    return cfg.preset == TurboPreset::Quality ||
        !(cfg.enable_bone_cache || cfg.enable_smart_shadows || cfg.enable_hiz_occlusion ||
          cfg.enable_staticprop_cull || cfg.enable_particle_cull || cfg.enable_interp_throttle);
}

static void ClearScene() {
    g_models.clear();
    g_propModels.clear();
    if (g_camValid.exchange(false, std::memory_order_relaxed)) {
        std::fill_n(g_thinkTrack, kThinkTrackSlots, ThinkTrackEntry{});
        g_thinkPassFrame = g_thinkPassId = 0;
        for (auto& s : g_visTrack) s.culledFrame.store(0, std::memory_order_relaxed);
        // Expire all borrowed poses without touching banks still in use.
        g_renderFrame.fetch_add(16, std::memory_order_relaxed);
    }
    g_lastShadowUpdateFrame = 0;
    g_camClipRowValid.store(false, std::memory_order_relaxed);
    g_localRenderable.store(nullptr, std::memory_order_relaxed);
    g_hiz.frameValid = g_hiz.needsRaster = false;
    if (!g_hiz.loadedMap.empty()) {
        g_hiz.loadedMap.clear();
        g_hiz.hasRasterMat = g_hiz.mapLoaded = false;
        g_hiz.tris.clear();
        g_hiz.blocks.clear();
        g_stats.hiz_occluder_tris.store(0, std::memory_order_relaxed);
        ++g_mapGeneration;
    }
}

static void Hook_ShadowPreRender(void* self) {
    const auto& cfg = g_cfg;
    if (!g_pEngineClient) AcquireInterfaces();
    const bool inGame = EngIsInGame();
    if (inGame) {
        if (!g_hud.in_world.exchange(true, std::memory_order_acq_rel)) {
            g_hud.queue_remaining.store(0, std::memory_order_relaxed);
            g_hud.dl_active.store(0, std::memory_order_relaxed);
            g_hud.dl_pending.store(0, std::memory_order_relaxed);
            g_hud.lua_last_tick.store(0, std::memory_order_relaxed);
            g_hud.last_active_tick.store(0, std::memory_order_relaxed);
        }
        FastJoin_OnFirstWorldFrame();
    } else {
        g_hud.in_world.store(false, std::memory_order_release);
    }

    if (!g_sceneReady.load(std::memory_order_acquire) || GetCurrentThreadId()!=frame::owner.load(std::memory_order_relaxed)) {
        g_origShadowPreRender(self);
        return;
    }
    if (g_poseStorage) g_poses.flush();
    frame::beginPass(g_renderFrame.fetch_add(1, std::memory_order_relaxed)+1);
    if (inGame && cfg.preset != TurboPreset::Quality) {
        if (!g_pEntityList || !g_pFileSystem) AcquireInterfaces();
        void* localEnt = GetLocalPlayerEntity();
        if (localEnt) {
            void* localRend = reinterpret_cast<uint8_t*>(localEnt) + 8;
            g_localRenderable.store(localRend, std::memory_order_relaxed);
            g_camOrigin = RenderableGetOrigin(localRend);
            g_camValid.store(true, std::memory_order_relaxed);
        } else {
            ClearScene();
            g_origShadowPreRender(self);
            return;
        }

        if (cfg.enable_hiz_occlusion) {
            const char* lvl = EngGetLevelName();
            if (!lvl || !lvl[0]) {
                ClearScene();
                g_origShadowPreRender(self);
                return;
            }
            if (g_hiz.loadedMap != lvl) {
                g_models.clear();
                g_propModels.clear();
                g_projectionPolicy = {};
                for (auto& policy : g_bandPolicy) policy = {};
                try { LoadBspOccluders(lvl); }
                catch (const std::bad_alloc&) {
                    g_hiz.mapLoaded=false;
                    TurboLog("RenderTurbo: BSP preparation ran out of memory, skipping visibility.");
                }
            }
        }
        g_hiz.frameValid  = false;
        g_hiz.needsRaster = (cfg.enable_hiz_occlusion && g_hiz.mapLoaded) ||
                            cfg.enable_staticprop_cull ||
                            cfg.enable_bone_cache ||
                            cfg.enable_particle_cull ||
                            cfg.enable_interp_throttle;
    } else {
        ClearScene();
    }

    g_origShadowPreRender(self);
}

static void Hook_ComputeShadowTextures(void* self, const void* pView, int leafCount, void* pLeafList) {
    const auto& cfg = g_cfg;
    frame::PassTimer timing(frame::Shadows);
    if (!OptimizeScene(cfg)) {
        g_origComputeShadows(self, pView, leafCount, pLeafList);
        return;
    }
    // At shadow preparation the engine can already supply the target view.
    // DrawModel revalidates against the authoritative view after this pass.
    if (pView && g_hiz.needsRaster && g_hiz.mapLoaded && g_pEngineClient &&
        cfg.enable_hiz_occlusion && cfg.parallel_scene && frame::mode()==1 &&
        GetCurrentThreadId()==frame::owner.load(std::memory_order_relaxed)) {
        g_depth.submit(g_hiz,EngWorldToScreen(),g_mapGeneration,g_jobPool.WorkerCount());
    }
    if (cfg.enable_smart_shadows && cfg.preset == TurboPreset::Custom && g_camValid.load(std::memory_order_relaxed)) {
        uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
        float dx = g_camOrigin.x - g_lastShadowCamOrg.x;
        float dy = g_camOrigin.y - g_lastShadowCamOrg.y;
        float dz = g_camOrigin.z - g_lastShadowCamOrg.z;
        float movedSq = dx * dx + dy * dy + dz * dz;

        // Refresh full RTT shadows every 2nd frame (or immediately if player moved > 48 units)
        if (g_lastShadowUpdateFrame && (curFrame - g_lastShadowUpdateFrame) < 2ULL && movedSq < (48.0f * 48.0f)) {
            g_stats.shadows_throttled.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_lastShadowUpdateFrame = curFrame;
        g_lastShadowCamOrg      = g_camOrigin;
    }
    g_origComputeShadows(self, pView, leafCount, pLeafList);
}

static std::mutex        g_renderHookMtx;
static std::atomic<bool> g_renderHooked{false};

} // namespace

void RenderTurbo_TryHook() {
    if (g_renderHooked.load(std::memory_order_acquire)) return;
    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) return;

    std::lock_guard<std::mutex> lk(g_renderHookMtx);
    if (g_renderHooked.load(std::memory_order_relaxed)) return;

    AcquireInterfaces();

    const auto& cfg = g_cfg;
    const bool observerOnly = ObserveOnly(cfg);
    // Install the shared world-entry observer first. Without it we cannot
    // establish a valid view lifetime, so leave every other hook disabled.
    void** shadowVt = FindRttiVTableWithOffset(hClient, ".?AVCClientShadowMgr@@", 0);
    const bool hookShadows = !observerOnly && cfg.enable_smart_shadows;
    DWORD oldProt = 0;
    const size_t span = sizeof(void*) * (hookShadows ? 14 : 1);
    if (!shadowVt || !shadowVt[14] || (hookShadows && !shadowVt[27]) ||
        !VirtualProtect(&shadowVt[14], span, PAGE_EXECUTE_READWRITE, &oldProt)) {
        TurboLog("RenderTurbo: PreRender unavailable, native scene retained.");
        g_renderHooked.store(true, std::memory_order_release);
        return;
    }
    g_origShadowPreRender = reinterpret_cast<FnShadowPreRender>(shadowVt[14]);
    shadowVt[14] = reinterpret_cast<void*>(&Hook_ShadowPreRender);
    if (hookShadows) {
        g_origComputeShadows = reinterpret_cast<FnComputeShadows>(shadowVt[27]);
        shadowVt[27] = reinterpret_cast<void*>(&Hook_ComputeShadowTextures);
    }
    VirtualProtect(&shadowVt[14], span, oldProt, &oldProt);
    if (observerOnly) {
        TurboLog("RenderTurbo: native scene, world entry observer only.");
        g_renderHooked.store(true, std::memory_order_release);
        return;
    }

    // Configure the immutable CPU tier once, not on every view pass.
    uint32_t hizWorkers = EnginePatch_GetHiZWorkerCount();
    g_hiz.useAVX2 = EnginePatch_HasAVX2();
    if (hizWorkers >= 2) {
        g_hiz.w       = 256;
        g_hiz.h       = 144;
        g_hiz.mipW    = 64;
        g_hiz.mipH    = 36;
        g_hiz.maxTris = 4096;
    } else {
        g_hiz.w       = 160;
        g_hiz.h       = 92;
        g_hiz.mipW    = 40;
        g_hiz.mipH    = 23;
        g_hiz.maxTris = 1536;
    }
    if (cfg.parallel_scene && (cfg.enable_hiz_occlusion || cfg.enable_staticprop_cull))
        g_jobPool.Start(hizWorkers, EnginePatch_GetHiZWorkerMask());

    if (hizWorkers>=2 && cfg.parallel_scene && cfg.enable_hiz_occlusion &&
        cfg.enable_smart_shadows) g_depth.start(hizWorkers>=4);

    // 1. Hook C_BaseAnimating IClientRenderable secondary vtable (voff=8):
    //    vt[16] = SetupBones, vt[10] = DrawModel -> patched across ALL .rdata subclasses!
    void** animRendVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseAnimating@@", 8);
    if (animRendVt) {
        if (cfg.enable_bone_cache && !g_origSetupBones && animRendVt[16])
            g_boneCache = new (std::nothrow) BoneCacheSlot[kBoneCacheSlots]();
        if (g_boneCache && !g_origSetupBones) {
            if (hizWorkers >= 2 && cfg.parallel_scene && g_poses.start()) {
                g_poseStorage = new (std::nothrow) PoseTask[kBoneCacheSlots];
                if (!g_poseStorage) g_poses.shutdown();
            }
            g_origSetupBones = reinterpret_cast<FnSetupBones>(animRendVt[16]);
            int nBones = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origSetupBones),
                                                   reinterpret_cast<void*>(&Hook_SetupBones));
            TurboLog("RenderTurbo: Hooked C_BaseAnimating::SetupBones (vt[16], orig=%p) across %d entity vtables.",
                     g_origSetupBones, nBones);
        }
        if ((cfg.enable_hiz_occlusion || cfg.enable_staticprop_cull) && !g_origDrawModel && animRendVt[10]) {
            g_origDrawModel = reinterpret_cast<FnDrawModel>(animRendVt[10]);
            int nDraw = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origDrawModel),
                                                  reinterpret_cast<void*>(&Hook_DrawModel));
            TurboLog("RenderTurbo: Hooked C_BaseAnimating::DrawModel (vt[10], orig=%p) across %d entity vtables (BSP Hi-Z + Small Culler).",
                     g_origDrawModel, nDraw);
        }
    } else {
        TurboLog("RenderTurbo: .?AVC_BaseAnimating@@ IClientRenderable vtable not found.");
    }

    // 1b. v5.2 Extend BSP Hi-Z Occlusion Culler to Scripted Entities & Players (previously bypassed C_BaseAnimating::DrawModel!)
    if (cfg.enable_hiz_occlusion) {
        auto hookRendDraw = [&](const char* rtti, FnDrawModel& origSlot, FnDrawModel hookFn, const char* label) {
            if (origSlot) return;
            void** vt = FindRttiVTableWithOffset(hClient, rtti, 8);
            if (!vt || !vt[10]) return;
            void* fn = vt[10];
            if (fn == reinterpret_cast<void*>(g_origDrawModel) ||
                fn == reinterpret_cast<void*>(&Hook_DrawModel) ||
                fn == reinterpret_cast<void*>(hookFn)) return;
            origSlot = reinterpret_cast<FnDrawModel>(fn);
            int n = ReplaceAllRdataVTableRefs(hClient, fn, reinterpret_cast<void*>(hookFn));
            if (n > 0) {
                TurboLog("RenderTurbo v6.0: Hooked %s::DrawModel (voff=8, vt[10], orig=%p) across %d vtables (BSP Hi-Z).",
                         label, fn, n);
            }
        };
        hookRendDraw(".?AVC_SENT_anim@@",   g_origSentAnimDraw, &Hook_SentAnimDrawModel, "C_SENT_anim");
        hookRendDraw(".?AVC_SENT_AI@@",     g_origSentAiDraw,   &Hook_SentAiDrawModel,   "C_SENT_AI");
        hookRendDraw(".?AVC_LuaNextBot@@",  g_origNextBotDraw,  &Hook_NextBotDrawModel,  "C_LuaNextBot");
        hookRendDraw(".?AVC_GMOD_Player@@", g_origPlayerDraw,   &Hook_PlayerDrawModel,   "C_GMOD_Player");
    }

    // 3. Hook StaticPropMgrClient004::DrawStaticProps (engine.dll vt[13]) for map static prop Hi-Z + small culler!
    if (cfg.enable_staticprop_cull && !g_staticPropHooked.load(std::memory_order_relaxed)) {
        HMODULE hEng = GetModuleHandleA("engine.dll");
        if (hEng) {
            auto ci = reinterpret_cast<FnCreateInterface>(GetProcAddress(hEng, "CreateInterface"));
            if (ci) {
                void* pSP = ci("StaticPropMgrClient004", nullptr);
                if (pSP) {
                    void** spVt = *reinterpret_cast<void***>(pSP);
                    if (spVt && spVt[13]) {
                        DWORD oldProt = 0;
                        if (VirtualProtect(&spVt[13], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
                            g_origDrawStaticProps = reinterpret_cast<FnDrawStaticProps>(spVt[13]);
                            if (cfg.native_prop_commands) {
                                const bool supported=g_propBackend.bind(hEng,ci("VEngineModel016",nullptr),spVt[13]);
                                TurboLog("Static model array | ABI=%s",supported ? "verified" : "fallback");
                            }
                            spVt[13] = reinterpret_cast<void*>(&Hook_DrawStaticProps);
                            VirtualProtect(&spVt[13], sizeof(void*), oldProt, &oldProt);
                            g_staticPropHooked.store(true, std::memory_order_release);
                            TurboLog("RenderTurbo: Hooked StaticPropMgrClient004::DrawStaticProps (vt[13], orig=%p) for StaticProp Hi-Z + Small Culler.",
                                     g_origDrawStaticProps);
                        }
                    }
                }
            }
        }
    }

    // 4. v4.1 Hook CNewParticleEffect::IClientRenderable::DrawModel (voff=16, vt[10]) for Particle Culler!
    if (cfg.enable_particle_cull && !g_particleHooked.load(std::memory_order_relaxed)) {
        void** partVt = FindRttiVTableWithOffset(hClient, ".?AVCNewParticleEffect@@", 16);
        if (partVt && partVt[10]) {
            g_origParticleDrawModel = reinterpret_cast<FnDrawModel>(partVt[10]);
            int nPart = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origParticleDrawModel),
                                                  reinterpret_cast<void*>(&Hook_ParticleDrawModel));
            if (nPart > 0) {
                g_particleHooked.store(true, std::memory_order_release);
                TurboLog("RenderTurbo v6.0: Hooked CNewParticleEffect::DrawModel (vt[10], orig=%p) across %d vtables (Frustum+Dist+HiZ Particle Culler).",
                         g_origParticleDrawModel, nPart);
            }
        }
    }

    // 5. v4.1 Hook C_BaseEntity & C_BaseAnimating::Interpolate (voff=0, vt[100]) for Behind-Camera & Far Throttle!
    if (cfg.enable_interp_throttle && !g_origBaseEntInterp) {
        void** entVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseEntity@@", 0);
        if (entVt && entVt[100]) {
            g_origBaseEntInterp = reinterpret_cast<FnInterpolate>(entVt[100]);
            int nEnt = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origBaseEntInterp),
                                                 reinterpret_cast<void*>(&Hook_BaseEntInterpolate));
            TurboLog("RenderTurbo v6.0: Hooked C_BaseEntity::Interpolate (vt[100], orig=%p) across %d entity vtables.",
                     g_origBaseEntInterp, nEnt);
        }
    }
    if (cfg.enable_interp_throttle && !g_origBaseAnimInterp) {
        void** animVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseAnimating@@", 0);
        if (animVt && animVt[100] && reinterpret_cast<void*>(animVt[100]) != reinterpret_cast<void*>(g_origBaseEntInterp)) {
            g_origBaseAnimInterp = reinterpret_cast<FnInterpolate>(animVt[100]);
            int nAnim = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origBaseAnimInterp),
                                                  reinterpret_cast<void*>(&Hook_BaseAnimInterpolate));
            TurboLog("RenderTurbo v6.0: Hooked C_BaseAnimating::Interpolate (vt[100], orig=%p) across %d entity vtables.",
                     g_origBaseAnimInterp, nAnim);
        }
    }

    // 6. v5.2 Hook UpdateClientSideAnimation (voff=0, vt[236]) across C_BaseAnimating / Players / NextBots!
    if (cfg.enable_bone_cache || cfg.enable_interp_throttle) {
        auto hookUcsa = [&](const char* rtti, FnUpdateClientSideAnim& origSlot, FnUpdateClientSideAnim hookFn, const char* label) {
            if (origSlot) return;
            void** vt = FindRttiVTableWithOffset(hClient, rtti, 0);
            if (!vt || !vt[236]) return;
            void* fn = vt[236];
            if (fn == reinterpret_cast<void*>(g_origBaseAnimUCSA) ||
                fn == reinterpret_cast<void*>(g_origGmodPlyUCSA) ||
                fn == reinterpret_cast<void*>(g_origHl2mpPlyUCSA) ||
                fn == reinterpret_cast<void*>(g_origNextBotUCSA) ||
                fn == reinterpret_cast<void*>(&Hook_BaseAnimUCSA) ||
                fn == reinterpret_cast<void*>(&Hook_GmodPlyUCSA) ||
                fn == reinterpret_cast<void*>(&Hook_Hl2mpPlyUCSA) ||
                fn == reinterpret_cast<void*>(&Hook_NextBotUCSA)) return;
            origSlot = reinterpret_cast<FnUpdateClientSideAnim>(fn);
            int n = ReplaceAllRdataVTableRefs(hClient, fn, reinterpret_cast<void*>(hookFn));
            if (n > 0) {
                TurboLog("RenderTurbo v6.0: Hooked %s::UpdateClientSideAnimation (vt[236], orig=%p) across %d vtables.",
                         label, fn, n);
            }
        };
        hookUcsa(".?AVC_BaseAnimating@@",          g_origBaseAnimUCSA, &Hook_BaseAnimUCSA, "C_BaseAnimating");
        hookUcsa(".?AVC_GMOD_Player@@",            g_origGmodPlyUCSA,  &Hook_GmodPlyUCSA,  "C_GMOD_Player");
        hookUcsa(".?AVC_HL2MP_Player@@",           g_origHl2mpPlyUCSA, &Hook_Hl2mpPlyUCSA, "C_HL2MP_Player");
        hookUcsa(".?AVC_NextBotCombatCharacter@@", g_origNextBotUCSA,  &Hook_NextBotUCSA,  "C_NextBotCombatCharacter");
    }

    // 7. v5.2 Hook Scripted Entity ClientThink (IClientThinkable voff=24, vt[1]) with CLIENT_THINK_ALWAYS detector!
    if (cfg.enable_interp_throttle) {
        void** baseAnimThinkVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseAnimating@@", 24);
        void* emptyBaseThink = (baseAnimThinkVt && baseAnimThinkVt[1]) ? baseAnimThinkVt[1] : nullptr;
        auto hookThink = [&](const char* rtti, FnClientThink& origSlot, FnClientThink hookFn, const char* label) {
            if (origSlot) return;
            void** vt = FindRttiVTableWithOffset(hClient, rtti, 24);
            if (!vt || !vt[1]) return;
            void* fn = vt[1];
            if (fn == emptyBaseThink ||
                fn == reinterpret_cast<void*>(g_origSentAnimThink) ||
                fn == reinterpret_cast<void*>(g_origSentAiThink) ||
                fn == reinterpret_cast<void*>(g_origNextBotThink) ||
                fn == reinterpret_cast<void*>(g_origSentPointThink)) return;
            origSlot = reinterpret_cast<FnClientThink>(fn);
            int n = ReplaceAllRdataVTableRefs(hClient, fn, reinterpret_cast<void*>(hookFn));
            if (n > 0) {
                TurboLog("RenderTurbo v6.0: Hooked %s::ClientThink (voff=24, vt[1], orig=%p) across %d vtables (safe CLIENT_THINK_ALWAYS throttle).",
                         label, fn, n);
            }
        };
        hookThink(".?AVC_SENT_anim@@",  g_origSentAnimThink,  &Hook_SentAnimClientThink,  "C_SENT_anim");
        hookThink(".?AVC_SENT_AI@@",    g_origSentAiThink,    &Hook_SentAiClientThink,    "C_SENT_AI");
        hookThink(".?AVC_LuaNextBot@@", g_origNextBotThink,   &Hook_NextBotClientThink,   "C_LuaNextBot");
        hookThink(".?AVC_SENT_point@@", g_origSentPointThink, &Hook_SentPointClientThink, "C_SENT_point");
    }

    g_sceneReady.store(true, std::memory_order_release);
    g_renderHooked.store(true, std::memory_order_release);
}

void RenderTurbo_OnPresent() {
    // ShadowPreRender counts view passes. A single Present can include multiple views.
}

void RenderTurbo_Shutdown() {
    g_sceneReady.store(false, std::memory_order_release);
    g_hiz.frameValid = false;
    g_camValid.store(false, std::memory_order_relaxed);
    g_depth.shutdown();
    g_poses.shutdown();
    g_jobPool.Shutdown();
    delete[] g_poseStorage;
    g_poseStorage = nullptr;
    delete[] g_boneCache;
    g_boneCache = nullptr;
}
