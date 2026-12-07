#include "config.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cctype>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// GModTurbo v3.2 Native Engine & Render Optimizer:
//   1. Adaptive C_BaseAnimating::SetupBones Distance Cache (IClientRenderable vt[16])
//   2. Half-Rate Smart RTT Shadow Cache (CClientShadowMgr::ComputeShadowTextures vt[27])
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
// 1. Adaptive C_BaseAnimating::SetupBones Distance Cache (IClientRenderable vt[16])
// ---------------------------------------------------------------------------
static constexpr size_t kBoneCacheSlots = 512; // power of 2
static constexpr int    kMaxCachedBones = 128;

struct BoneCacheSlot {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    void*     renderable  = nullptr;
    uint64_t  lastFrame   = 0;
    int       numBones    = 0;
    int       boneMask    = 0;
    Vec3      lastOrigin  = {};
    Matrix3x4 bones[kMaxCachedBones];
};

static BoneCacheSlot* g_boneCache = nullptr;

// v3.6 Camera clip-plane row (WorldToScreenMatrix row 3) for lock-free behind-camera SetupBones culling
static float             g_camClipRowW[4] = {};
static std::atomic<bool> g_camClipRowValid{false};

using FnSetupBones = bool (*)(void* renderable, Matrix3x4* pBoneToWorldOut, int nMaxBones, int boneMask, float currentTime);
static FnSetupBones g_origSetupBones = nullptr;

static inline size_t HashPtr(const void* p) {
    uintptr_t x = reinterpret_cast<uintptr_t>(p) >> 4;
    x ^= x >> 16;
    x *= 0x45d9f3bU;
    x ^= x >> 16;
    return static_cast<size_t>(x) & (kBoneCacheSlots - 1);
}

static bool Hook_SetupBones(void* renderable, Matrix3x4* pBoneToWorldOut, int nMaxBones, int boneMask, float currentTime) {
    g_stats.bones_total_calls.fetch_add(1, std::memory_order_relaxed);

    if (!g_cfg.enable_bone_cache || !g_boneCache || !renderable || !pBoneToWorldOut ||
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

    // v3.6 Behind-Camera Frustum Check: entities strictly behind the camera plane (> 250u away)
    // do not need 144Hz skeleton recalculation -> throttle to 1/8 rate (1/12 in Extreme preset)!
    bool behindCam = false;
    if (distSq > (250.0f * 250.0f) && g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y + g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -24.0f) {
            behindCam = true;
        }
    }

    float closeDist = (g_cfg.preset == TurboPreset::Extreme) ? 450.0f : 700.0f;
    // Close range in front of camera: always full 100% bone update rate!
    if (!behindCam && distSq < (closeDist * closeDist)) {
        return g_origSetupBones(renderable, pBoneToWorldOut, nMaxBones, boneMask, currentTime);
    }

    // Adaptive update cadence:
    //   Behind camera: 8 frames (12 in Extreme)
    //   In front: 700..1500u -> 2 frames; >1500u -> 4 frames (Extreme: 450..900u -> 2, 900..1500u -> 4, >1500u -> 8)
    uint64_t interval = 2ULL;
    if (behindCam) {
        interval = (g_cfg.preset == TurboPreset::Extreme) ? 12ULL : 8ULL;
    } else if (g_cfg.preset == TurboPreset::Extreme) {
        if (distSq >= (1500.0f * 1500.0f))      interval = 8ULL;
        else if (distSq >= (900.0f * 900.0f))   interval = 4ULL;
        else                                    interval = 2ULL;
    } else {
        interval = (distSq < (1500.0f * 1500.0f)) ? 2ULL : 4ULL;
    }
    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);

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
            // Only serve cached bones if entity hasn't jumped/moved sharply (> 16 units)
            if (movedSq < (16.0f * 16.0f)) {
                std::memcpy(pBoneToWorldOut, slot.bones, size_t(nMaxBones) * sizeof(Matrix3x4));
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
// 2. Conservative BSP worldspawn Software Hi-Z Occlusion Culler (160 x 90)
//    Uses exact perspective-correct invW = 1 / clipW (immune to Z-range quirks!)
//    and ONLY culls when WorldToScreenMatrix matches 100% byte-for-byte.
// ---------------------------------------------------------------------------
static constexpr int kHiZW = 160;
static constexpr int kHiZH = 90;
static constexpr size_t kMaxOccluderTris = 4096;

struct OccluderTri {
    Vec3  v0, v1, v2;
    float area;
};

struct HiZState {
    std::string              loadedMap;
    std::vector<OccluderTri> tris;
    float                    invW[kHiZW * kHiZH];
    VMatrix                  mat{};
    bool                     needsRaster = false;
    bool                     frameValid  = false;
    bool                     mapLoaded   = false;
};

static HiZState g_hiz;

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

static bool ContainsIgnoreCase(const std::string& hay, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (hay.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) != needle[j]) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

static bool IsMaterialConservativeOpaque(const std::string& mat) {
    static const char* kBadTokens[] = {
        "glass", "window", "grate", "fence", "chain", "wire", "bars",
        "water", "nodraw", "clip", "invis", "trans", "decal", "sky",
        "tool", "trigger", "fog", "hint", "skip", "portal", "mirror",
        "foliage", "leaf", "leaves", "bush", "tree", "alpha", "mesh"
    };
    for (const char* tok : kBadTokens) {
        if (ContainsIgnoreCase(mat, tok)) return false;
    }
    return true;
}

static bool LoadBspOccluders(const char* levelName) {
    g_hiz.tris.clear();
    g_hiz.mapLoaded  = false;
    g_hiz.frameValid = false;
    g_stats.hiz_occluder_tris.store(0, std::memory_order_relaxed);

    if (!g_pFileSystem || !levelName || !levelName[0]) return false;

    void* baseFs = reinterpret_cast<uint8_t*>(g_pFileSystem) + 8;
    void** vt    = *reinterpret_cast<void***>(baseFs);
    auto fnRead  = reinterpret_cast<FnFS_Read> (vt[0]);
    auto fnOpen  = reinterpret_cast<FnFS_Open> (vt[2]);
    auto fnClose = reinterpret_cast<FnFS_Close>(vt[3]);
    auto fnSeek  = reinterpret_cast<FnFS_Seek> (vt[4]);

    void* hFile = fnOpen(baseFs, levelName, "rb", "GAME");
    if (!hFile) return false;

    BspHeader hdr{};
    bool hdrOk = (fnRead(baseFs, &hdr, sizeof(hdr), hFile) == sizeof(hdr)) &&
                 hdr.ident == 0x50534256 && hdr.version >= 19 && hdr.version <= 21;
    if (!hdrOk) {
        fnClose(baseFs, hFile);
        return false;
    }

    auto readLump = [&](int lumpIdx, auto& vec) -> bool {
        const BspLump& l = hdr.lumps[lumpIdx];
        if (l.filelen <= 0 || l.filelen > 64 * 1024 * 1024) return false;
        using T = typename std::remove_reference<decltype(vec)>::type::value_type;
        if (l.filelen % sizeof(T) != 0) return false;
        vec.resize(size_t(l.filelen) / sizeof(T));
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

    // Optional material name filtering lumps (if present, used for extra glass/grate filtering)
    bool hasMatNames = readLump(2, texDatas) && readLump(44, strTable) && readLump(43, strData);
    fnClose(baseFs, hFile);

    if (!ok || models.empty()) return false;

    // Extract ONLY LUMP_MODELS[0] (permanent static worldspawn brushes — never doors/breakables!)
    const BspModel& world = models[0];
    int firstFace = std::max(0, world.firstface);
    int endFace   = std::min<int>(static_cast<int>(faces.size()), firstFace + world.numfaces);

    // Exclude SURF_SKY(0x4) | SURF_WARP(0x8) | SURF_TRANS(0x10) | SURF_NOPORTAL(0x20) |
    //         SURF_TRIGGER(0x40) | SURF_NODRAW(0x80) | SURF_HINT(0x100) | SURF_SKIP(0x200) | SURF_SKY2D(0x2)
    constexpr int32_t kRejectSurfMask = 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200;

    std::vector<OccluderTri> candidates;
    candidates.reserve(4096);

    for (int fi = firstFace; fi < endFace; ++fi) {
        const BspFace& f = faces[fi];
        if (f.dispinfo >= 0) continue;           // Skip displacements
        if (f.numedges < 3 || f.numedges > 64) continue;
        if (f.area < 8192.0f) continue;          // Only large solid walls/buildings (>= 90x90 units)
        if (f.texinfo < 0 || size_t(f.texinfo) >= texInfos.size()) continue;

        const BspTexInfo& ti = texInfos[f.texinfo];
        if (ti.flags & kRejectSurfMask) continue;

        if (hasMatNames && ti.texdata >= 0 && size_t(ti.texdata) < texDatas.size()) {
            int sid = texDatas[ti.texdata].nameStringTableID;
            if (sid >= 0 && size_t(sid) < strTable.size()) {
                int soff = strTable[sid];
                if (soff >= 0 && size_t(soff) < strData.size()) {
                    std::string mname(&strData[soff]);
                    if (!IsMaterialConservativeOpaque(mname)) continue;
                }
            }
        }

        // Collect face polygon vertices
        Vec3 poly[64];
        int  polyN = 0;
        for (int e = 0; e < f.numedges && polyN < 64; ++e) {
            int seIdx = f.firstedge + e;
            if (seIdx < 0 || size_t(seIdx) >= surfEdges.size()) { polyN = 0; break; }
            int32_t se = surfEdges[seIdx];
            uint32_t edgeIdx = static_cast<uint32_t>(se >= 0 ? se : -se);
            if (edgeIdx >= edges.size()) { polyN = 0; break; }
            uint16_t vIdx = (se >= 0) ? edges[edgeIdx].v[0] : edges[edgeIdx].v[1];
            if (vIdx >= verts.size()) { polyN = 0; break; }
            poly[polyN++] = verts[vIdx];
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

        // Fan triangulate convex BSP face
        for (int i = 1; i + 1 < polyN; ++i) {
            candidates.push_back(OccluderTri{ poly[0], poly[i], poly[i + 1], f.area });
        }
    }

    // Keep largest solid world walls first (up to kMaxOccluderTris)
    if (candidates.size() > kMaxOccluderTris) {
        std::nth_element(candidates.begin(), candidates.begin() + kMaxOccluderTris, candidates.end(),
                         [](const OccluderTri& a, const OccluderTri& b) { return a.area > b.area; });
        candidates.resize(kMaxOccluderTris);
    }

    g_hiz.tris      = std::move(candidates);
    g_hiz.loadedMap = levelName;
    g_hiz.mapLoaded = !g_hiz.tris.empty();
    g_stats.hiz_occluder_tris.store(g_hiz.tris.size(), std::memory_order_relaxed);
    TurboLog("HiZ Occlusion: Loaded %zu solid worldspawn occluder tris from %s", g_hiz.tris.size(), levelName);
    return g_hiz.mapLoaded;
}

static inline bool ProjectPointInvW(const VMatrix& M, const Vec3& p, float& sx, float& sy, float& invW) {
    float w = M.m[3][0] * p.x + M.m[3][1] * p.y + M.m[3][2] * p.z + M.m[3][3];
    if (w <= 12.0f) return false;
    invW = 1.0f / w;
    float nx = (M.m[0][0] * p.x + M.m[0][1] * p.y + M.m[0][2] * p.z + M.m[0][3]) * invW;
    float ny = (M.m[1][0] * p.x + M.m[1][1] * p.y + M.m[1][2] * p.z + M.m[1][3]) * invW;
    sx = (nx * 0.5f + 0.5f) * float(kHiZW);
    sy = (0.5f - ny * 0.5f) * float(kHiZH);
    return true;
}

static inline float EdgeFn(float ax, float ay, float bx, float by, float cx, float cy) {
    return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
}

static void RasterizeHiZFrame(const VMatrix& mat) {
    g_hiz.mat = mat;
    g_camClipRowW[0] = mat.m[3][0];
    g_camClipRowW[1] = mat.m[3][1];
    g_camClipRowW[2] = mat.m[3][2];
    g_camClipRowW[3] = mat.m[3][3];
    g_camClipRowValid.store(true, std::memory_order_release);
    std::memset(g_hiz.invW, 0, sizeof(g_hiz.invW)); // 0.0f = infinity

    if (g_cfg.enable_hiz_occlusion && g_hiz.mapLoaded) {
        for (const OccluderTri& t : g_hiz.tris) {
            float x0, y0, iw0, x1, y1, iw1, x2, y2, iw2;
            if (!ProjectPointInvW(mat, t.v0, x0, y0, iw0)) continue;
            if (!ProjectPointInvW(mat, t.v1, x1, y1, iw1)) continue;
            if (!ProjectPointInvW(mat, t.v2, x2, y2, iw2)) continue;

            float area = EdgeFn(x0, y0, x1, y1, x2, y2);
            if (std::fabs(area) < 4.0f) continue; // Ignore tiny distant slivers (< 4 coarse pixels)
            if (area < 0.0f) {
                std::swap(x1, x2); std::swap(y1, y2); std::swap(iw1, iw2);
                area = -area;
            }

            int minX = std::max(0, static_cast<int>(std::ceil(std::min({ x0, x1, x2 }))));
            int maxX = std::min(kHiZW - 1, static_cast<int>(std::floor(std::max({ x0, x1, x2 }))));
            int minY = std::max(0, static_cast<int>(std::ceil(std::min({ y0, y1, y2 }))));
            int maxY = std::min(kHiZH - 1, static_cast<int>(std::floor(std::max({ y0, y1, y2 }))));
            if (minX > maxX || minY > maxY) continue;

            float invArea = 1.0f / area;
            for (int py = minY; py <= maxY; ++py) {
                float fy = float(py) + 0.5f;
                float* row = g_hiz.invW + py * kHiZW;
                for (int px = minX; px <= maxX; ++px) {
                    float fx = float(px) + 0.5f;
                    float w0 = EdgeFn(x1, y1, x2, y2, fx, fy);
                    if (w0 < 0.0f) continue;
                    float w1 = EdgeFn(x2, y2, x0, y0, fx, fy);
                    if (w1 < 0.0f) continue;
                    float w2 = EdgeFn(x0, y0, x1, y1, fx, fy);
                    if (w2 < 0.0f) continue;
                    float iw = (w0 * iw0 + w1 * iw1 + w2 * iw2) * invArea;
                    if (iw > row[px]) row[px] = iw;
                }
            }
        }
    }
    g_hiz.frameValid = true;
}

// Projected Screen-Size Culler (3 cycles, zero sqrt!): skips tiny distant debris/props
// that project smaller than N pixels on screen (never culls players/vehicles in Quality/Balanced/MaxFPS!)
static inline bool IsSmallModelCulled(const Vec3& bmin, const Vec3& bmax, float distSq) {
    float minDistSq = 1400.0f * 1400.0f;
    float maxRadSq  = 42.0f * 42.0f;
    float ratioSq   = 0.0028f * 0.0028f; // Quality: < ~3px @ 1080p, tiny props only
    if (g_cfg.preset == TurboPreset::Balanced) {
        minDistSq = 1000.0f * 1000.0f;
        maxRadSq  = 56.0f * 56.0f;
        ratioSq   = 0.0055f * 0.0055f;   // Balanced: < ~6px
    } else if (g_cfg.preset == TurboPreset::MaxFPS) {
        minDistSq = 800.0f * 800.0f;
        maxRadSq  = 68.0f * 68.0f;
        ratioSq   = 0.0095f * 0.0095f;   // MaxFPS: < ~10px
    } else if (g_cfg.preset == TurboPreset::Extreme) {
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

static bool IsRenderableOccludedByHiZ_Inner(const Vec3& org, const Vec3& bmin, const Vec3& bmax, float distSq) {
    if (distSq < (360.0f * 360.0f)) return false;

    // Conservative +24 unit AABB padding on every axis so peeking limbs/weapons NEVER pop
    float x0 = org.x + bmin.x - 24.0f, x1 = org.x + bmax.x + 24.0f;
    float y0 = org.y + bmin.y - 24.0f, y1 = org.y + bmax.y + 24.0f;
    float z0 = org.z + bmin.z - 24.0f, z1 = org.z + bmax.z + 24.0f;

    float minSX = 1e9f, maxSX = -1e9f, minSY = 1e9f, maxSY = -1e9f;
    float maxBoxInvW = 0.0f;

    const Vec3 corners[8] = {
        {x0,y0,z0}, {x1,y0,z0}, {x0,y1,z0}, {x1,y1,z0},
        {x0,y0,z1}, {x1,y0,z1}, {x0,y1,z1}, {x1,y1,z1}
    };
    for (int i = 0; i < 8; ++i) {
        float sx, sy, iw;
        if (!ProjectPointInvW(g_hiz.mat, corners[i], sx, sy, iw)) {
            return false; // Straddles near plane -> never cull
        }
        if (sx < minSX) minSX = sx;
        if (sx > maxSX) maxSX = sx;
        if (sy < minSY) minSY = sy;
        if (sy > maxSY) maxSY = sy;
        if (iw > maxBoxInvW) maxBoxInvW = iw;
    }

    int ix0 = std::max(0, static_cast<int>(std::floor(minSX)));
    int ix1 = std::min(kHiZW - 1, static_cast<int>(std::ceil(maxSX)));
    int iy0 = std::max(0, static_cast<int>(std::floor(minSY)));
    int iy1 = std::min(kHiZH - 1, static_cast<int>(std::ceil(maxSY)));
    if (ix0 > ix1 || iy0 > iy1) return false; // Completely off-screen (Source frustum handles it)

    // Require solid wall to be strictly >= 3% closer across EVERY covered Hi-Z cell
    float thresholdInvW = maxBoxInvW * 1.03f;
    for (int py = iy0; py <= iy1; ++py) {
        const float* row = g_hiz.invW + py * kHiZW;
        for (int px = ix0; px <= ix1; ++px) {
            if (row[px] <= thresholdInvW) {
                return false; // At least one pixel potentially visible!
            }
        }
    }
    return true;
}

static bool IsEntityOccludedByHiZ(void* renderable, bool& outSmallCulled) {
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

    Vec3 bmin{}, bmax{};
    RenderableGetBounds(renderable, bmin, bmax);

    if (g_cfg.enable_staticprop_cull && IsSmallModelCulled(bmin, bmax, distSq)) {
        outSmallCulled = true;
        return true;
    }
    if (!g_cfg.enable_hiz_occlusion || !g_hiz.mapLoaded) return false;
    return IsRenderableOccludedByHiZ_Inner(org, bmin, bmax, distSq);
}

using FnDrawModel = int (*)(void* renderable, int flags);
static FnDrawModel g_origDrawModel = nullptr;

static int Hook_DrawModel(void* renderable, int flags) {
    if ((g_cfg.enable_hiz_occlusion || g_cfg.enable_staticprop_cull) && renderable &&
        (flags & 1) != 0 && (flags & 0x48000000) == 0) {
        // Lazy-rasterize Hi-Z on the VERY FIRST main-view DrawModel call of this frame so
        // WorldToScreenMatrix() is 100% the current frame's exact main camera matrix (zero 1-frame lag!).
        if (g_hiz.needsRaster && g_pEngineClient) {
            g_hiz.needsRaster = false;
            RasterizeHiZFrame(EngWorldToScreen());
        }
        if (g_hiz.frameValid && renderable != g_localRenderable.load(std::memory_order_relaxed)) {
            bool smallCulled = false;
            if (IsEntityOccludedByHiZ(renderable, smallCulled)) {
                if (smallCulled) g_stats.small_models_culled.fetch_add(1, std::memory_order_relaxed);
                else             g_stats.hiz_culled_models.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        }
    }
    return g_origDrawModel(renderable, flags);
}

// ---------------------------------------------------------------------------
// 2b. v3.6 StaticPropMgrClient004::DrawStaticProps (engine.dll vt[13])
//     Extends BSP Hi-Z + Screen-Size Culler to ALL 1,500-4,000 map static props!
//     Zero heap allocations per frame, 100% WorldToScreenMatrix view-pass guarded.
// ---------------------------------------------------------------------------
using FnDrawStaticProps = void (*)(void* self, void** pProps, int count, bool bShadowDepth, bool bWireframe);
static FnDrawStaticProps g_origDrawStaticProps = nullptr;
static std::atomic<bool> g_staticPropHooked{false};
static std::vector<void*> g_filteredStaticProps;

static void Hook_DrawStaticProps(void* self, void** pProps, int count, bool bShadowDepth, bool bWireframe) {
    if (!g_cfg.enable_staticprop_cull || bShadowDepth || bWireframe || !pProps || count <= 0 || !g_pEngineClient) {
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    if (g_hiz.needsRaster) {
        g_hiz.needsRaster = false;
        RasterizeHiZFrame(EngWorldToScreen());
    }

    if (!g_hiz.frameValid) {
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    // 100% view-pass guard ONCE for the entire batch (water/mirror/skybox never culled!)
    const VMatrix& curMat = EngWorldToScreen();
    if (std::memcmp(&curMat, &g_hiz.mat, sizeof(VMatrix)) != 0) {
        g_origDrawStaticProps(self, pProps, count, bShadowDepth, bWireframe);
        return;
    }

    g_filteredStaticProps.clear();
    if (g_filteredStaticProps.capacity() < static_cast<size_t>(count)) {
        g_filteredStaticProps.reserve(static_cast<size_t>(count));
    }

    uint64_t culled = 0;
    const bool doHiZ = g_cfg.enable_hiz_occlusion && g_hiz.mapLoaded;
    for (int i = 0; i < count; ++i) {
        void* prop = pProps[i];
        if (!prop) continue;

        const Vec3& org = RenderableGetOrigin(prop);
        float dx = org.x - g_camOrigin.x;
        float dy = org.y - g_camOrigin.y;
        float dz = org.z - g_camOrigin.z;
        float distSq = dx * dx + dy * dy + dz * dz;

        Vec3 bmin{}, bmax{};
        RenderableGetBounds(prop, bmin, bmax);

        if (IsSmallModelCulled(bmin, bmax, distSq) ||
            (doHiZ && IsRenderableOccludedByHiZ_Inner(org, bmin, bmax, distSq))) {
            ++culled;
            continue;
        }
        g_filteredStaticProps.push_back(prop);
    }

    if (culled > 0) {
        g_stats.staticprops_culled.fetch_add(culled, std::memory_order_relaxed);
    }
    if (g_filteredStaticProps.empty()) return;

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
    if (g_cfg.enable_particle_cull && renderable && g_camValid.load(std::memory_order_relaxed)) {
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
                    if (g_cfg.preset == TurboPreset::Balanced)     maxDist = 2400.0f;
                    else if (g_cfg.preset == TurboPreset::MaxFPS)  maxDist = 1600.0f;
                    else if (g_cfg.preset == TurboPreset::Extreme) maxDist = 1100.0f;

                    bool cull = (distSq > (maxDist * maxDist));
                    if (!cull && g_camClipRowValid.load(std::memory_order_acquire)) {
                        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
                        if (clipW < -(rad + 48.0f)) {
                            cull = true;
                        }
                    }
                    if (!cull && g_cfg.enable_hiz_occlusion && g_hiz.mapLoaded &&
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
    if (!g_cfg.enable_interp_throttle || !ent || !g_camValid.load(std::memory_order_relaxed)) {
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

    bool behindCam = false;
    if (g_camClipRowValid.load(std::memory_order_acquire)) {
        float clipW = g_camClipRowW[0] * org.x + g_camClipRowW[1] * org.y +
                      g_camClipRowW[2] * org.z + g_camClipRowW[3];
        if (clipW < -32.0f) {
            behindCam = true;
        }
    }

    uint64_t interval = 1ULL;
    if (behindCam) {
        interval = (g_cfg.preset == TurboPreset::Extreme) ? 6ULL : 4ULL;
    } else {
        float farDist = (g_cfg.preset == TurboPreset::MaxFPS || g_cfg.preset == TurboPreset::Extreme)
                        ? 1200.0f : 1600.0f;
        if (distSq < (farDist * farDist)) {
            return false;
        }
        if ((g_cfg.preset == TurboPreset::MaxFPS || g_cfg.preset == TurboPreset::Extreme) &&
            distSq >= (2200.0f * 2200.0f)) {
            interval = 4ULL;
        } else {
            interval = 2ULL;
        }
    }

    uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
    if (((curFrame + HashPtr(ent)) % interval) != 0ULL) {
        g_stats.interp_throttled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static bool Hook_BaseEntInterpolate(void* ent, double currentTimeRaw) {
    if (ShouldThrottleInterpolate(ent)) {
        return true; // Return true so entity stays registered in InterpolateList!
    }
    return g_origBaseEntInterp(ent, currentTimeRaw);
}

static bool Hook_BaseAnimInterpolate(void* ent, double currentTimeRaw) {
    if (ShouldThrottleInterpolate(ent)) {
        return true;
    }
    return g_origBaseAnimInterp(ent, currentTimeRaw);
}

// ---------------------------------------------------------------------------
// 3. CClientShadowMgr Hooks:
//    - PreRender (vt[14]): Updates per-frame camera + arms BSP Hi-Z raster ONCE per frame
//    - ComputeShadowTextures (vt[27]): Half-rate smart RTT shadow cache in Quality preset!
// ---------------------------------------------------------------------------
using FnShadowPreRender   = void (*)(void* self);
using FnComputeShadows    = void (*)(void* self, const void* pView, int leafCount, void* pLeafList);

static FnShadowPreRender g_origShadowPreRender = nullptr;
static FnComputeShadows  g_origComputeShadows  = nullptr;
static uint64_t          g_lastShadowUpdateFrame = 0;
static Vec3              g_lastShadowCamOrg{};

static void Hook_ShadowPreRender(void* self) {
    AcquireInterfaces();
    g_renderFrame.fetch_add(1, std::memory_order_relaxed);

    if (EngIsInGame()) {
        if (!g_hud.in_world.exchange(true, std::memory_order_acq_rel)) {
            g_hud.queue_remaining.store(0, std::memory_order_relaxed);
            g_hud.dl_active.store(0, std::memory_order_relaxed);
            g_hud.dl_pending.store(0, std::memory_order_relaxed);
            g_hud.lua_last_tick.store(0, std::memory_order_relaxed);
            g_hud.last_active_tick.store(0, std::memory_order_relaxed);
        }
        if (FastJoin_IsInProgress()) {
            FastJoin_OnFirstWorldFrame();
        }
        void* localEnt = GetLocalPlayerEntity();
        if (localEnt) {
            void* localRend = reinterpret_cast<uint8_t*>(localEnt) + 8;
            g_localRenderable.store(localRend, std::memory_order_relaxed);
            g_camOrigin = RenderableGetOrigin(localRend);
            g_camValid.store(true, std::memory_order_relaxed);
        }

        if (g_cfg.enable_hiz_occlusion) {
            const char* lvl = EngGetLevelName();
            if (lvl && lvl[0] && g_hiz.loadedMap != lvl) {
                LoadBspOccluders(lvl);
            }
        }
        g_hiz.frameValid  = false;
        g_hiz.needsRaster = (g_cfg.enable_hiz_occlusion && g_hiz.mapLoaded) ||
                            g_cfg.enable_staticprop_cull ||
                            g_cfg.enable_bone_cache ||
                            g_cfg.enable_particle_cull ||
                            g_cfg.enable_interp_throttle;
    } else {
        g_hud.in_world.store(false, std::memory_order_release);
        g_camValid.store(false, std::memory_order_relaxed);
        g_camClipRowValid.store(false, std::memory_order_relaxed);
        g_localRenderable.store(nullptr, std::memory_order_relaxed);
        g_hiz.frameValid  = false;
        g_hiz.needsRaster = false;
    }

    g_origShadowPreRender(self);
}

static void Hook_ComputeShadowTextures(void* self, const void* pView, int leafCount, void* pLeafList) {
    if (g_cfg.enable_smart_shadows && g_cfg.preset == TurboPreset::Quality && g_camValid.load(std::memory_order_relaxed)) {
        uint64_t curFrame = g_renderFrame.load(std::memory_order_relaxed);
        float dx = g_camOrigin.x - g_lastShadowCamOrg.x;
        float dy = g_camOrigin.y - g_lastShadowCamOrg.y;
        float dz = g_camOrigin.z - g_lastShadowCamOrg.z;
        float movedSq = dx * dx + dy * dy + dz * dz;

        // Refresh full RTT shadows every 2nd frame (or immediately if player moved > 48 units)
        if ((curFrame - g_lastShadowUpdateFrame) < 2ULL && movedSq < (48.0f * 48.0f)) {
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
    if (!g_cfg.enable_bone_cache && !g_cfg.enable_smart_shadows &&
        !g_cfg.enable_hiz_occlusion && !g_cfg.enable_staticprop_cull &&
        !g_cfg.enable_particle_cull && !g_cfg.enable_interp_throttle) return;

    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) return;

    std::lock_guard<std::mutex> lk(g_renderHookMtx);
    if (g_renderHooked.load(std::memory_order_relaxed)) return;

    AcquireInterfaces();

    // 1. Hook C_BaseAnimating IClientRenderable secondary vtable (voff=8):
    //    vt[16] = SetupBones, vt[10] = DrawModel -> patched across ALL .rdata subclasses!
    void** animRendVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseAnimating@@", 8);
    if (animRendVt) {
        if (g_cfg.enable_bone_cache && !g_origSetupBones) {
            g_boneCache = new BoneCacheSlot[kBoneCacheSlots]();
            g_origSetupBones = reinterpret_cast<FnSetupBones>(animRendVt[16]);
            int nBones = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origSetupBones),
                                                   reinterpret_cast<void*>(&Hook_SetupBones));
            TurboLog("RenderTurbo: Hooked C_BaseAnimating::SetupBones (vt[16], orig=%p) across %d entity vtables.",
                     g_origSetupBones, nBones);
        }
        if ((g_cfg.enable_hiz_occlusion || g_cfg.enable_staticprop_cull) && !g_origDrawModel) {
            g_origDrawModel = reinterpret_cast<FnDrawModel>(animRendVt[10]);
            int nDraw = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origDrawModel),
                                                  reinterpret_cast<void*>(&Hook_DrawModel));
            TurboLog("RenderTurbo: Hooked C_BaseAnimating::DrawModel (vt[10], orig=%p) across %d entity vtables (BSP Hi-Z + Small Culler).",
                     g_origDrawModel, nDraw);
        }
    } else {
        TurboLog("RenderTurbo: .?AVC_BaseAnimating@@ IClientRenderable vtable not found.");
    }

    // 2. Hook CClientShadowMgr (voff=0): vt[14] = PreRender, vt[27] = ComputeShadowTextures
    void** shadowVt = FindRttiVTableWithOffset(hClient, ".?AVCClientShadowMgr@@", 0);
    if (shadowVt) {
        DWORD oldProt = 0;
        if (VirtualProtect(&shadowVt[14], sizeof(void*) * 14, PAGE_EXECUTE_READWRITE, &oldProt)) {
            g_origShadowPreRender = reinterpret_cast<FnShadowPreRender>(shadowVt[14]);
            shadowVt[14] = reinterpret_cast<void*>(&Hook_ShadowPreRender);

            if (g_cfg.enable_smart_shadows) {
                g_origComputeShadows = reinterpret_cast<FnComputeShadows>(shadowVt[27]);
                shadowVt[27] = reinterpret_cast<void*>(&Hook_ComputeShadowTextures);
            }
            VirtualProtect(&shadowVt[14], sizeof(void*) * 14, oldProt, &oldProt);
            TurboLog("RenderTurbo: Hooked CClientShadowMgr::PreRender (vt[14]) & ComputeShadowTextures (vt[27], SmartShadows=%s).",
                     g_cfg.enable_smart_shadows ? "ON" : "OFF");
        }
    } else {
        TurboLog("RenderTurbo: .?AVCClientShadowMgr@@ vtable not found.");
    }

    // 3. Hook StaticPropMgrClient004::DrawStaticProps (engine.dll vt[13]) for map static prop Hi-Z + small culler!
    if (!g_staticPropHooked.load(std::memory_order_relaxed)) {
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
    if (!g_particleHooked.load(std::memory_order_relaxed)) {
        void** partVt = FindRttiVTableWithOffset(hClient, ".?AVCNewParticleEffect@@", 16);
        if (partVt && partVt[10]) {
            g_origParticleDrawModel = reinterpret_cast<FnDrawModel>(partVt[10]);
            int nPart = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origParticleDrawModel),
                                                  reinterpret_cast<void*>(&Hook_ParticleDrawModel));
            if (nPart > 0) {
                g_particleHooked.store(true, std::memory_order_release);
                TurboLog("RenderTurbo v5.0: Hooked CNewParticleEffect::DrawModel (vt[10], orig=%p) across %d vtables (Frustum+Dist+HiZ Particle Culler).",
                         g_origParticleDrawModel, nPart);
            }
        }
    }

    // 5. v4.1 Hook C_BaseEntity & C_BaseAnimating::Interpolate (voff=0, vt[100]) for Behind-Camera & Far Throttle!
    if (!g_origBaseEntInterp) {
        void** entVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseEntity@@", 0);
        if (entVt && entVt[100]) {
            g_origBaseEntInterp = reinterpret_cast<FnInterpolate>(entVt[100]);
            int nEnt = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origBaseEntInterp),
                                                 reinterpret_cast<void*>(&Hook_BaseEntInterpolate));
            TurboLog("RenderTurbo v5.0: Hooked C_BaseEntity::Interpolate (vt[100], orig=%p) across %d entity vtables.",
                     g_origBaseEntInterp, nEnt);
        }
    }
    if (!g_origBaseAnimInterp) {
        void** animVt = FindRttiVTableWithOffset(hClient, ".?AVC_BaseAnimating@@", 0);
        if (animVt && animVt[100] && reinterpret_cast<void*>(animVt[100]) != reinterpret_cast<void*>(g_origBaseEntInterp)) {
            g_origBaseAnimInterp = reinterpret_cast<FnInterpolate>(animVt[100]);
            int nAnim = ReplaceAllRdataVTableRefs(hClient, reinterpret_cast<void*>(g_origBaseAnimInterp),
                                                  reinterpret_cast<void*>(&Hook_BaseAnimInterpolate));
            TurboLog("RenderTurbo v5.0: Hooked C_BaseAnimating::Interpolate (vt[100], orig=%p) across %d entity vtables.",
                     g_origBaseAnimInterp, nAnim);
        }
    }

    g_renderHooked.store(true, std::memory_order_release);
}

void RenderTurbo_OnPresent() {
    // Frame counter is ticked strictly once per game frame inside Hook_ShadowPreRender.
}

void RenderTurbo_Shutdown() {
    g_hiz.frameValid = false;
    g_camValid.store(false, std::memory_order_relaxed);
}
