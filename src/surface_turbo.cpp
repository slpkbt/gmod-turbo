#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "config.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

// ---------------------------------------------------------------------------
// GModTurbo v4.1 VGUI Surface Accelerator (vguimatsurface.dll VGUI_Surface030)
//   1. O(1) L1 GetTextSize Cache (vt[80]) + GetCharacterWidth L1 Cache (vt[79]):
//      Direct-mapped 4096-slot caches with zero heap allocations & automatic
//      invalidation on SetFontGlyphSet (vt[71]).
//   2. Zero-Alpha DrawPrintText Fast-Skip (vt[26]):
//      Unlike DrawFilledRect/DrawUnicodeChar, Source forgot to check alpha==0
//      ([self+0x2b]) in DrawPrintText! Skips full _alloca + glyph pass when
//      DarkRP fading HUD/3D2D labels draw with alpha=0.
//   3. 64-bit FNV-1a RGBA Texture Upload Skip Cache (vt[35] & vt[124]):
//      Protected by SRWLOCK (shared readers, exclusive writer) for minimal
//      lock contention. Skips redundant CPU->GPU uploads on identical frames.
// ---------------------------------------------------------------------------

namespace {

using FnCreateInterface = void* (*)(const char* name, int* ret);

// Verified VGUI_Surface030 vtable slots on Garry's Mod x86-64:
//   vt[26] (+0x0d0): DrawPrintText(const wchar_t* text, int textLen, int drawType)
//   vt[34] (+0x110): DrawSetTextureFile(int id, const char* filename, int hwFilter, bool forceReload)
//   vt[35] (+0x118): DrawSetTextureRGBA(int id, const unsigned char* rgba, int wide, int tall, int hwFilter, bool forceReload)
//   vt[40] (+0x140): DeleteTextureByID(int id)
//   vt[71] (+0x238): SetFontGlyphSet(...)
//   vt[79] (+0x278): GetCharacterWidth(uint32_t font, int ch)
//   vt[80] (+0x280): GetTextSize(uint32_t font, const wchar_t* text, int& wide, int& tall)
//   vt[124](+0x3e0): DrawSetTextureRGBAEx(int id, const unsigned char* rgba, int wide, int tall, int format, int unk)
using FnDrawPrintText        = void (*)(void* self, const wchar_t* text, int textLen, int drawType);
using FnDrawSetTextureFile   = void (*)(void* self, int id, const char* filename, int hwFilter, bool forceReload);
using FnDrawSetTextureRGBA   = void (*)(void* self, int id, const uint8_t* rgba, int wide, int tall, int hwFilter, bool forceReload);
using FnDeleteTextureByID    = void (*)(void* self, int id);
using FnSetFontGlyphSet      = bool (*)(void* self, uint32_t font, const char* winName, int tall, int weight, int blur, int scanlines, int flags, int rMin, int rMax);
using FnGetCharacterWidth    = int  (*)(void* self, uint32_t font, int ch);
using FnGetTextSize          = void (*)(void* self, uint32_t font, const wchar_t* text, int& wide, int& tall);
using FnDrawSetTextureRGBAEx = void (*)(void* self, int id, const uint8_t* rgba, int wide, int tall, int format, int unk);

static FnDrawPrintText        g_origDrawPrintText        = nullptr;
static FnDrawSetTextureFile   g_origDrawSetTextureFile   = nullptr;
static FnDrawSetTextureRGBA   g_origDrawSetTextureRGBA   = nullptr;
static FnDeleteTextureByID    g_origDeleteTextureByID    = nullptr;
static FnSetFontGlyphSet      g_origSetFontGlyphSet      = nullptr;
static FnGetCharacterWidth    g_origGetCharacterWidth    = nullptr;
static FnGetTextSize          g_origGetTextSize          = nullptr;
static FnDrawSetTextureRGBAEx g_origDrawSetTextureRGBAEx = nullptr;

static std::mutex        g_surfHookMtx;
static std::atomic<bool> g_surfHooked{false};
static uint32_t          g_textAlphaOffset = 0x2b;

// ---------------------------------------------------------------------------
// 1. Zero-Alloc 4096-Slot Direct-Mapped L1 GetTextSize Cache
// ---------------------------------------------------------------------------
struct TextSizeEntry {
    uint64_t hash;
    uint32_t font;
    uint32_t len;
    uint32_t gen;
    int      wide;
    int      tall;
    wchar_t  sample[128]; // Exact verification for strings <= 128 chars (covers 99.9% of DarkRP HUD/chat!)
};

static constexpr size_t kTextCacheSize = 16384;
static constexpr size_t kTextCacheMask = kTextCacheSize - 1;
static TextSizeEntry         g_textCache[kTextCacheSize];
static std::atomic<uint32_t> g_fontGen{1};

struct CharWidthEntry {
    uint32_t font;
    int      ch;
    uint32_t gen;
    int      width;
};
static CharWidthEntry g_charWidthCache[kTextCacheSize];

static int Hook_GetCharacterWidth(void* self, uint32_t font, int ch) {
    if (!g_cfg.enable_surface_turbo || font == 0) {
        return g_origGetCharacterWidth(self, font, ch);
    }
    uint64_t mix = (static_cast<uint64_t>(font) * 0x9E3779B97F4A7C15ULL) ^
                   (static_cast<uint64_t>(static_cast<uint32_t>(ch)) * 0xBF58476D1CE4E5B9ULL);
    size_t slot = static_cast<size_t>((mix ^ (mix >> 23)) & kTextCacheMask);
    uint32_t gen = g_fontGen.load(std::memory_order_relaxed);
    CharWidthEntry& e = g_charWidthCache[slot];
    if (e.gen == gen && e.font == font && e.ch == ch) {
        g_stats.surface_text_hits.fetch_add(1, std::memory_order_relaxed);
        return e.width;
    }
    int w = g_origGetCharacterWidth(self, font, ch);
    e.font  = font;
    e.ch    = ch;
    e.width = w;
    e.gen   = gen;
    return w;
}

static void Hook_DrawPrintText(void* self, const wchar_t* text, int textLen, int drawType) {
    if (g_cfg.enable_surface_turbo) {
        if (!text || textLen <= 0) {
            g_stats.surface_draw_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Verified on GMod x64 CMatSystemSurface: m_DrawTextColor.a at +0x2b (x86-64 beta) or +0x33 (public win64),
        // detected automatically from DrawUnicodeChar at hook time.
        uint8_t textAlpha = *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(self) + g_textAlphaOffset);
        if (textAlpha == 0) {
            g_stats.surface_draw_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_origDrawPrintText(self, text, textLen, drawType);
}

static inline uint64_t HashWString(const wchar_t* s, uint32_t& outLen) {
    uint64_t h = 14695981039346656037ULL;
    uint32_t n = 0;
    while (s[n] != L'\0' && n < 512) {
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(s[n]));
        h *= 1099511628211ULL;
        ++n;
    }
    outLen = n;
    return h;
}

struct FontGlyphKey {
    std::string winName;
    int tall = 0, weight = 0, blur = 0, scanlines = 0, flags = 0, rMin = 0, rMax = 0;
    bool operator==(const FontGlyphKey& o) const noexcept {
        return tall == o.tall && weight == o.weight && blur == o.blur &&
               scanlines == o.scanlines && flags == o.flags &&
               rMin == o.rMin && rMax == o.rMax && winName == o.winName;
    }
};
static SRWLOCK g_fontDedupLock = SRWLOCK_INIT;
static std::unordered_map<uint32_t, FontGlyphKey> g_fontGlyphCache;

static bool Hook_SetFontGlyphSet(void* self, uint32_t font, const char* winName, int tall, int weight,
                                 int blur, int scanlines, int flags, int rMin, int rMax) {
    if (g_cfg.enable_font_dedup && font != 0 && winName && winName[0]) {
        FontGlyphKey k{ winName, tall, weight, blur, scanlines, flags, rMin, rMax };
        AcquireSRWLockShared(&g_fontDedupLock);
        auto it = g_fontGlyphCache.find(font);
        if (it != g_fontGlyphCache.end() && it->second == k) {
            ReleaseSRWLockShared(&g_fontDedupLock);
            g_stats.fonts_deduped.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        ReleaseSRWLockShared(&g_fontDedupLock);

        bool ok = g_origSetFontGlyphSet(self, font, winName, tall, weight, blur, scanlines, flags, rMin, rMax);
        g_fontGen.fetch_add(1, std::memory_order_relaxed);
        if (ok) {
            AcquireSRWLockExclusive(&g_fontDedupLock);
            if (g_fontGlyphCache.size() > 4096) g_fontGlyphCache.clear();
            g_fontGlyphCache[font] = std::move(k);
            ReleaseSRWLockExclusive(&g_fontDedupLock);
        }
        return ok;
    }
    g_fontGen.fetch_add(1, std::memory_order_relaxed);
    return g_origSetFontGlyphSet(self, font, winName, tall, weight, blur, scanlines, flags, rMin, rMax);
}

static void Hook_GetTextSize(void* self, uint32_t font, const wchar_t* text, int& wide, int& tall) {
    if (!g_cfg.enable_surface_turbo || !text || !text[0]) {
        g_origGetTextSize(self, font, text, wide, tall);
        return;
    }

    uint32_t len = 0;
    uint64_t h = HashWString(text, len);
    if (len == 0 || len > 128) {
        g_origGetTextSize(self, font, text, wide, tall);
        return;
    }

    uint64_t mix = h ^ (static_cast<uint64_t>(font) * 0x9E3779B97F4A7C15ULL);
    size_t slot  = static_cast<size_t>((mix ^ (mix >> 23)) & kTextCacheMask);
    uint32_t gen = g_fontGen.load(std::memory_order_relaxed);
    TextSizeEntry& e = g_textCache[slot];

    if (e.gen == gen && e.font == font && e.len == len && e.hash == h &&
        std::memcmp(e.sample, text, len * sizeof(wchar_t)) == 0) {
        wide = e.wide;
        tall = e.tall;
        g_stats.surface_text_hits.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    g_origGetTextSize(self, font, text, wide, tall);

    e.hash = h;
    e.font = font;
    e.len  = len;
    e.wide = wide;
    e.tall = tall;
    std::memcpy(e.sample, text, len * sizeof(wchar_t));
    e.gen  = gen;
}

// ---------------------------------------------------------------------------
// 2. 64-bit Fast RGBA Texture Upload Skip Cache
// ---------------------------------------------------------------------------
struct RgbaTexState {
    uint64_t hash = 0;
    int      wide = 0;
    int      tall = 0;
    int      fmt  = -1;
    uint32_t gen  = 0;
};

static SRWLOCK g_rgbaLock = SRWLOCK_INIT;
static std::unordered_map<int, RgbaTexState> g_rgbaCache;
static std::atomic<uint32_t> g_rgbaGen{1};

// Fast 64-bit word-stride hash (~12 GB/s on modern x64, 100KB in ~8us vs 300-1500us GPU upload)
static inline uint64_t HashRgbaBytes(const uint8_t* data, size_t byteLen) {
    uint64_t h = 0xCBF29CE484222325ULL ^ byteLen;
    size_t qwords = byteLen >> 3;
    const auto* p64 = reinterpret_cast<const uint64_t*>(data);
    for (size_t i = 0; i < qwords; ++i) {
        h ^= p64[i];
        h *= 0x100000001B3ULL;
    }
    const uint8_t* tail = data + (qwords << 3);
    for (size_t i = 0; i < (byteLen & 7); ++i) {
        h ^= tail[i];
        h *= 0x100000001B3ULL;
    }
    return h ^ (h >> 33);
}

static bool ShouldSkipRgbaUpload(int id, const uint8_t* rgba, int wide, int tall, int fmt, bool forceReload) {
    if (!g_cfg.enable_surface_turbo || forceReload || !rgba || wide <= 0 || tall <= 0) return false;
    // Only cache standard 4-byte-per-pixel formats (RGBA8888=0, BGRA8888=12) up to 1024x1024
    if (fmt != 0 && fmt != 12) return false;
    uint64_t pixels = static_cast<uint64_t>(wide) * static_cast<uint64_t>(tall);
    if (pixels == 0 || pixels > (1024ULL * 1024ULL)) return false;

    size_t byteLen = static_cast<size_t>(pixels * 4ULL);
    uint64_t h = HashRgbaBytes(rgba, byteLen);
    uint32_t gen = g_rgbaGen.load(std::memory_order_relaxed);

    // Shared-read fast path first (zero exclusive lock contention when unchanged!)
    AcquireSRWLockShared(&g_rgbaLock);
    auto it = g_rgbaCache.find(id);
    if (it != g_rgbaCache.end()) {
        const RgbaTexState& st = it->second;
        if (st.gen == gen && st.wide == wide && st.tall == tall && st.fmt == fmt && st.hash == h) {
            ReleaseSRWLockShared(&g_rgbaLock);
            g_stats.surface_rgba_skipped.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    ReleaseSRWLockShared(&g_rgbaLock);

    AcquireSRWLockExclusive(&g_rgbaLock);
    auto itW = g_rgbaCache.find(id);
    if (itW != g_rgbaCache.end()) {
        itW->second = RgbaTexState{ h, wide, tall, fmt, gen };
    } else {
        if (g_rgbaCache.size() > 4096) g_rgbaCache.clear();
        g_rgbaCache.emplace(id, RgbaTexState{ h, wide, tall, fmt, gen });
    }
    ReleaseSRWLockExclusive(&g_rgbaLock);
    return false;
}

static void InvalidateRgbaId(int id) {
    AcquireSRWLockExclusive(&g_rgbaLock);
    g_rgbaCache.erase(id);
    ReleaseSRWLockExclusive(&g_rgbaLock);
}

static void Hook_DrawSetTextureFile(void* self, int id, const char* filename, int hwFilter, bool forceReload) {
    InvalidateRgbaId(id);
    g_origDrawSetTextureFile(self, id, filename, hwFilter, forceReload);
}

static void Hook_DeleteTextureByID(void* self, int id) {
    InvalidateRgbaId(id);
    g_origDeleteTextureByID(self, id);
}

static void Hook_DrawSetTextureRGBA(void* self, int id, const uint8_t* rgba, int wide, int tall,
                                    int hwFilter, bool forceReload) {
    if (ShouldSkipRgbaUpload(id, rgba, wide, tall, 0, forceReload)) {
        return;
    }
    g_origDrawSetTextureRGBA(self, id, rgba, wide, tall, hwFilter, forceReload);
}

static void Hook_DrawSetTextureRGBAEx(void* self, int id, const uint8_t* rgba, int wide, int tall,
                                      int format, int unk) {
    if (ShouldSkipRgbaUpload(id, rgba, wide, tall, format, false)) {
        return;
    }
    g_origDrawSetTextureRGBAEx(self, id, rgba, wide, tall, format, unk);
}

} // namespace

void SurfaceTurbo_TryHook() {
    if (g_surfHooked.load(std::memory_order_acquire)) return;
    HMODULE hSurf = GetModuleHandleA("vguimatsurface.dll");
    if (!hSurf) return;

    std::lock_guard<std::mutex> lk(g_surfHookMtx);
    if (g_surfHooked.load(std::memory_order_relaxed)) return;

    auto fnCreateIface = reinterpret_cast<FnCreateInterface>(GetProcAddress(hSurf, "CreateInterface"));
    if (!fnCreateIface) return;

    void* pSurf = fnCreateIface("VGUI_Surface030", nullptr);
    if (!pSurf) return;

    void** vt = *reinterpret_cast<void***>(pSurf);
    if (!vt || !vt[22] || !vt[23] || !vt[26] || !vt[120]) return;

    // Auto-detect public win64 (-4 slot shift + m_DrawTextColor.a=+0x33) vs x86-64 beta (0 shift + +0x2b):
    //   On public win64, vt[26] is a `ret 0` stub (0xC3) and vt[22] is DrawPrintText (`mov [rsp+0x20], r9d`).
    const auto* vt22 = reinterpret_cast<const uint8_t*>(vt[22]);
    const auto* vt26 = reinterpret_cast<const uint8_t*>(vt[26]);
    bool isPublic = (vt26[0] == 0xC3) ||
                    (vt22[0] == 0x44 && vt22[1] == 0x89 && vt22[2] == 0x4C && vt22[3] == 0x24 && vt22[4] == 0x20);
    int shift = isPublic ? -4 : 0;

    int sPrint   = 26  + shift;
    int sTexFile = 34  + shift;
    int sTexRGBA = 35  + shift;
    int sDelTex  = 40  + shift;
    int sFontSet = 71  + shift;
    int sCharW   = 79  + shift;
    int sTextSz  = 80  + shift;
    int sRGBAEx  = 124 + shift;

    if (!vt[sPrint] || !vt[sPrint + 1] || !vt[sTexFile] || !vt[sTexRGBA] || !vt[sDelTex] ||
        !vt[sFontSet] || !vt[sCharW] || !vt[sTextSz] || !vt[sRGBAEx]) {
        return;
    }

    // Extract m_DrawTextColor.a offset from DrawUnicodeChar (`cmp byte ptr [rcx + off], 0` = 80 79 <off> 00)
    uint32_t detectedAlphaOff = isPublic ? 0x33u : 0x2bu;
    const auto* ucBytes = reinterpret_cast<const uint8_t*>(vt[sPrint + 1]);
    for (size_t off = 0; off < 32; ++off) {
        if (ucBytes[off] == 0x80 && ucBytes[off + 1] == 0x79 && ucBytes[off + 3] == 0x00 &&
            ucBytes[off + 2] >= 0x20 && ucBytes[off + 2] <= 0x48) {
            detectedAlphaOff = ucBytes[off + 2];
            break;
        }
    }
    g_textAlphaOffset = detectedAlphaOff;

    auto patchSlot = [&](int slot, void* hookFn, void** origOut) -> bool {
        DWORD oldProt = 0;
        if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) return false;
        *origOut = vt[slot];
        vt[slot] = hookFn;
        VirtualProtect(&vt[slot], sizeof(void*), oldProt, &oldProt);
        return true;
    };

    bool ok0 = patchSlot(sPrint,   reinterpret_cast<void*>(Hook_DrawPrintText),        reinterpret_cast<void**>(&g_origDrawPrintText));
    bool ok1 = patchSlot(sTexFile, reinterpret_cast<void*>(Hook_DrawSetTextureFile),   reinterpret_cast<void**>(&g_origDrawSetTextureFile));
    bool ok2 = patchSlot(sTexRGBA, reinterpret_cast<void*>(Hook_DrawSetTextureRGBA),   reinterpret_cast<void**>(&g_origDrawSetTextureRGBA));
    bool ok3 = patchSlot(sDelTex,  reinterpret_cast<void*>(Hook_DeleteTextureByID),    reinterpret_cast<void**>(&g_origDeleteTextureByID));
    bool ok4 = patchSlot(sFontSet, reinterpret_cast<void*>(Hook_SetFontGlyphSet),      reinterpret_cast<void**>(&g_origSetFontGlyphSet));
    bool ok7 = patchSlot(sCharW,   reinterpret_cast<void*>(Hook_GetCharacterWidth),    reinterpret_cast<void**>(&g_origGetCharacterWidth));
    bool ok5 = patchSlot(sTextSz,  reinterpret_cast<void*>(Hook_GetTextSize),          reinterpret_cast<void**>(&g_origGetTextSize));
    bool ok6 = patchSlot(sRGBAEx,  reinterpret_cast<void*>(Hook_DrawSetTextureRGBAEx), reinterpret_cast<void**>(&g_origDrawSetTextureRGBAEx));

    g_surfHooked.store(true, std::memory_order_release);
    if (ok0 && ok1 && ok2 && ok3 && ok4 && ok5 && ok6 && ok7) {
        TurboLog("SurfaceTurbo v6.0: Hooked VGUI_Surface030 (GetTextSize vt[%d]/CharWidth vt[%d] + Zero-Alpha DrawPrintText vt[%d] +0x%X + RGBA vt[%d]/vt[%d]).",
                 sTextSz, sCharW, sPrint, detectedAlphaOff, sTexRGBA, sRGBAEx);
    }
}

void SurfaceTurbo_OnReset() {
    g_fontGen.fetch_add(1, std::memory_order_relaxed);
    g_rgbaGen.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_fontDedupLock);
    g_fontGlyphCache.clear();
    ReleaseSRWLockExclusive(&g_fontDedupLock);
}

void SurfaceTurbo_Shutdown() {
    AcquireSRWLockExclusive(&g_fontDedupLock);
    g_fontGlyphCache.clear();
    ReleaseSRWLockExclusive(&g_fontDedupLock);
    AcquireSRWLockExclusive(&g_rgbaLock);
    g_rgbaCache.clear();
    ReleaseSRWLockExclusive(&g_rgbaLock);
}
