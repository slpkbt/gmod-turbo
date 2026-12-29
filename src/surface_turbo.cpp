#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "config.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <cwchar>
#include <emmintrin.h>

// VGUI_Surface030. Cache metrics, never draw calls. Even transparent text
// may advance the cursor used by the following draw.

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
using FnDrawSetTextureFile   = void (*)(void* self, int id, const char* filename, int hwFilter, bool forceReload);
using FnDrawSetTextureRGBA   = void (*)(void* self, int id, const uint8_t* rgba, int wide, int tall, int hwFilter, bool forceReload);
using FnDeleteTextureByID    = bool (*)(void* self, int id);
using FnSetFontGlyphSet      = bool (*)(void* self, uint32_t font, const char* winName, int tall, int weight, int blur, int scanlines, int flags, int rMin, int rMax);
using FnGetCharacterWidth    = int  (*)(void* self, uint32_t font, int ch);
using FnGetTextSize          = void (*)(void* self, uint32_t font, const wchar_t* text, int& wide, int& tall);
using FnDrawSetTextureRGBAEx = void (*)(void* self, int id, const uint8_t* rgba, int wide, int tall, int format, int unk);

static FnDrawSetTextureFile   g_origDrawSetTextureFile   = nullptr;
static FnDrawSetTextureRGBA   g_origDrawSetTextureRGBA   = nullptr;
static FnDeleteTextureByID    g_origDeleteTextureByID    = nullptr;
static FnSetFontGlyphSet      g_origSetFontGlyphSet      = nullptr;
static FnGetCharacterWidth    g_origGetCharacterWidth    = nullptr;
static FnGetTextSize          g_origGetTextSize          = nullptr;
static FnDrawSetTextureRGBAEx g_origDrawSetTextureRGBAEx = nullptr;

static std::mutex        g_surfHookMtx;
static std::atomic<bool> g_surfHooked{false};
// Exactly one thread owns mutable cache storage. Other callers delegate
// directly to VGUI. Reset and foreign writes invalidate by generation.
static std::atomic<DWORD> g_surfaceOwner{0};
static bool OnSurfaceThread() {
    const DWORD current = GetCurrentThreadId();
    DWORD owner = g_surfaceOwner.load(std::memory_order_relaxed);
    if (!owner && g_surfaceOwner.compare_exchange_strong(owner,current,std::memory_order_relaxed))
        return true;
    return owner == current;
}

static_assert(sizeof(wchar_t)==2);
static constexpr size_t kLabelLimit = 128;
struct TextSizeEntry {
    uint64_t hash;
    uint32_t font;
    uint32_t len;
    uint32_t gen;
    int      wide;
    int      tall;
    wchar_t  sample[kLabelLimit];
};

static constexpr size_t kTextCacheSize = 8192;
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
    if (!g_cfg.enable_surface_turbo || font == 0 || !OnSurfaceThread()) {
        return g_origGetCharacterWidth(self, font, ch);
    }
    uint64_t mix = (static_cast<uint64_t>(font) * 0x9E3779B97F4A7C15ULL) ^
                   (static_cast<uint64_t>(static_cast<uint32_t>(ch)) * 0xBF58476D1CE4E5B9ULL);
    size_t slot = static_cast<size_t>((mix ^ (mix >> 23)) & kTextCacheMask);
    uint32_t gen = g_fontGen.load(std::memory_order_acquire);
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

// The baseline Windows CRT compares a byte at a time on this build.
// SSE2 is available on every supported x64 CPU. Never read past the end.
static bool EqualBytes(const void* left, const void* right, size_t bytes) {
    const auto* a = static_cast<const uint8_t*>(left);
    const auto* b = static_cast<const uint8_t*>(right);
    auto match = [&](size_t offset) {
        const auto av = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a+offset));
        const auto bv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b+offset));
        return _mm_cmpeq_epi8(av,bv);
    };
    size_t pos=0;
    for (; pos+64<=bytes; pos+=64) {
        const auto lo = _mm_and_si128(match(pos),match(pos+16));
        const auto hi = _mm_and_si128(match(pos+32),match(pos+48));
        if (_mm_movemask_epi8(_mm_and_si128(lo,hi)) != 0xffff) return false;
    }
    for (; pos+16<=bytes; pos+=16)
        if (_mm_movemask_epi8(match(pos)) != 0xffff) return false;
    if (pos==bytes) return true;
    if (bytes>=16) return _mm_movemask_epi8(match(bytes-16))==0xffff;
    return !std::memcmp(a,b,bytes);
}

// Bound both scan and hash to the cache limit. Each block is read only
// after establishing that it lies entirely before the terminator. Split
// independent words into two accumulators to shorten the multiply chain.
static uint64_t LabelHash(const wchar_t* text, uint32_t& len, uint32_t font) {
    uint64_t a = font * 0x9E3779B97F4A7C15ULL, b = ~a;
    const wchar_t* p = text;
    for (; size_t(p-text) < kLabelLimit; p+=8) {
        if (!p[0] || !p[1] || !p[2] || !p[3] ||
            !p[4] || !p[5] || !p[6] || !p[7]) break;
        uint64_t word[2];
        std::memcpy(word,p,sizeof(word));
        a = (a ^ word[0]) * 0x100000001B3ULL;
        b = (b ^ word[1]) * 0x9E3779B97F4A7C15ULL;
    }
    while (size_t(p-text) < kLabelLimit && *p) a = (a ^ *p++) * 0x100000001B3ULL;
    len = uint32_t(p-text) + (*p!=0);
    uint64_t h = a ^ (b >> 1) ^ (b << 63);
    h = (h ^ (h >> 31)) * 0xBF58476D1CE4E5B9ULL;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBULL;
    return h ^ (h >> 32);
}

struct FontGlyphKey {
    uint32_t font, reset;
    int tall, weight, blur, scanlines, flags, rMin, rMax;
    char name[128];
};
static std::atomic<uint32_t> g_fontReset{1};
static FontGlyphKey g_fonts[512]{};

static bool Hook_SetFontGlyphSet(void* self, uint32_t font, const char* winName, int tall, int weight,
                                 int blur, int scanlines, int flags, int rMin, int rMax) {
    auto apply = [&] {
        const bool ok = g_origSetFontGlyphSet(self,font,winName,tall,weight,blur,scanlines,flags,rMin,rMax);
        g_fontGen.fetch_add(1,std::memory_order_release);
        return ok;
    };
    if (!OnSurfaceThread()) {
        const bool ok = apply();
        g_fontReset.fetch_add(1,std::memory_order_release);
        return ok;
    }

    auto& slot = g_fonts[font & 511];
    const auto reset = g_fontReset.load(std::memory_order_acquire);
    const size_t len = winName ? strnlen(winName,sizeof(slot.name)) : 0;
    const bool cache = g_cfg.enable_font_dedup && font && len && len < sizeof(slot.name);
    if (cache && slot.font==font && slot.reset==reset && slot.tall==tall &&
        slot.weight==weight && slot.blur==blur && slot.scanlines==scanlines &&
        slot.flags==flags && slot.rMin==rMin && slot.rMax==rMax && !std::strcmp(slot.name,winName)) {
        g_stats.fonts_deduped.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    // Even a failed setter or a setter with dedup disabled invalidates
    // the preceding signature. Never retain a stale successful request.
    slot.font=0;
    const bool ok = apply();
    if (cache && ok) {
        slot={font,reset,tall,weight,blur,scanlines,flags,rMin,rMax,{}};
        std::memcpy(slot.name,winName,len+1);
    }
    return ok;
}

static void Hook_GetTextSize(void* self, uint32_t font, const wchar_t* text, int& wide, int& tall) {
    if (!g_cfg.enable_surface_turbo || !font || !text || !text[0] || !OnSurfaceThread()) {
        g_origGetTextSize(self, font, text, wide, tall);
        return;
    }

    uint32_t len;
    const auto h = LabelHash(text,len,font);
    if (len > kLabelLimit) {
        g_origGetTextSize(self,font,text,wide,tall);
        return;
    }

    const size_t slot = size_t(h & kTextCacheMask);
    const auto gen = g_fontGen.load(std::memory_order_acquire);
    auto matches = [&](const TextSizeEntry& e) {
        return e.gen==gen && e.hash==h && e.font==font && e.len==len &&
               EqualBytes(e.sample,text,len*sizeof(wchar_t));
    };
    auto& first = g_textCache[slot];
    auto& second = g_textCache[slot ^ 1];
    const auto* hit = matches(first) ? &first : (matches(second) ? &second : nullptr);
    if (hit) {
        wide = hit->wide;
        tall = hit->tall;
        g_stats.surface_text_hits.fetch_add(1,std::memory_order_relaxed);
        return;
    }

    g_origGetTextSize(self,font,text,wide,tall);
    auto& e = (first.gen==gen && second.gen!=gen) ? second : first;
    e.hash = h;
    e.font = font;
    e.len  = len;
    e.wide = wide;
    e.tall = tall;
    std::memcpy(e.sample, text, len * sizeof(wchar_t));
    e.gen  = gen;
}

// ---------------------------------------------------------------------------
// Non-Quality upload cache. A 4 MiB arena covers one 1024x1024 upload,
// sixteen 256x256 textures or 256 small textures. No per-upload allocation.
// Each page tracks the slot whose complete image is still valid there.
// A collision may cause an extra upload but cannot turn into a false hit.
struct RgbaTexState {
    int id, wide, tall, fmt, option;
    bool extended;
    uint32_t gen;
};
static constexpr size_t kRgbaPage = 16 * 1024, kRgbaPages = 256;
alignas(64) static uint8_t g_rgbaBytes[kRgbaPage * kRgbaPages];
static uint8_t g_rgbaOwner[kRgbaPages];
static RgbaTexState g_rgbaCache[kRgbaPages]{};
static std::atomic<uint32_t> g_rgbaGen{1};
static std::atomic<bool> g_uploadReady{false};

static void InvalidateRgbaId(int id) {
    if (!OnSurfaceThread()) {
        g_rgbaGen.fetch_add(1,std::memory_order_release);
        return;
    }
    auto& slot = g_rgbaCache[unsigned(id) % kRgbaPages];
    if (slot.id==id) slot.gen=0;
}

static bool ShouldSkipRgbaUpload(int id, const uint8_t* rgba, int wide, int tall, int fmt,
                                 bool forceReload, int option, bool extended) {
    const auto& cfg = g_cfg;
    const uint64_t pixels = uint64_t(wide)*uint64_t(tall);
    if (cfg.preset==TurboPreset::Quality || !cfg.enable_surface_turbo || forceReload ||
        id<0 || !rgba || wide<=0 || tall<=0 || (fmt!=0 && fmt!=12) ||
        pixels>sizeof(g_rgbaBytes)/4 || !OnSurfaceThread()) {
        InvalidateRgbaId(id);
        return false;
    }
    const auto gen = g_rgbaGen.load(std::memory_order_acquire);
    const size_t bytes = size_t(pixels)*4;
    const size_t pages = (bytes+kRgbaPage-1)/kRgbaPage;
    const size_t first = (unsigned(id) % (kRgbaPages/pages))*pages;
    const uint8_t key = uint8_t(unsigned(id) % kRgbaPages);
    auto& st = g_rgbaCache[key];
    auto* dest = g_rgbaBytes + first*kRgbaPage;
    if (st.gen==gen && st.id==id && st.wide==wide && st.tall==tall &&
        st.fmt==fmt && st.option==option && st.extended==extended) {
        size_t i=0;
        while (i<pages && g_rgbaOwner[first+i]==key) ++i;
        if (i==pages && !std::memcmp(dest+bytes-4,rgba+bytes-4,4) &&
            EqualBytes(dest,rgba,bytes)) {
            g_stats.surface_rgba_skipped.fetch_add(1,std::memory_order_relaxed);
            return true;
        }
    }
    std::memcpy(dest,rgba,bytes);
    std::memset(g_rgbaOwner+first,key,pages);
    st={id,wide,tall,fmt,option,extended,gen};
    return false;
}

static void Hook_DrawSetTextureFile(void* self, int id, const char* filename, int hwFilter, bool forceReload) {
    InvalidateRgbaId(id);
    g_origDrawSetTextureFile(self, id, filename, hwFilter, forceReload);
    InvalidateRgbaId(id);
}

static bool Hook_DeleteTextureByID(void* self, int id) {
    InvalidateRgbaId(id);
    const bool result = g_origDeleteTextureByID(self, id);
    InvalidateRgbaId(id);
    return result;
}

// A driver call can synchronously enter a second VGUI method. Never skip
// a nested upload or reuse data from an overlapping foreign write.
static thread_local bool g_uploadActive = false;
template<class Fn>
static void UploadTexture(int id, const uint8_t* rgba, int wide, int tall, int format,
                          bool forceReload, int option, bool extended, Fn upload) {
    if (!g_uploadReady.load(std::memory_order_acquire)) {
        upload();
        return;
    }
    if (!OnSurfaceThread()) {
        g_rgbaGen.fetch_add(1,std::memory_order_release);
        upload();
        g_rgbaGen.fetch_add(1,std::memory_order_release);
        return;
    }
    if (g_uploadActive) {
        InvalidateRgbaId(id);
        upload();
        InvalidateRgbaId(id);
        return;
    }
    if (ShouldSkipRgbaUpload(id,rgba,wide,tall,format,forceReload,option,extended)) return;
    g_uploadActive=true;
    upload();
    g_uploadActive=false;
}

static void Hook_DrawSetTextureRGBA(void* self, int id, const uint8_t* rgba, int wide, int tall,
                                    int hwFilter, bool forceReload) {
    UploadTexture(id,rgba,wide,tall,0,forceReload,hwFilter,false,[&] {
        g_origDrawSetTextureRGBA(self,id,rgba,wide,tall,hwFilter,forceReload);
    });
}

static void Hook_DrawSetTextureRGBAEx(void* self, int id, const uint8_t* rgba, int wide, int tall,
                                      int format, int unk) {
    UploadTexture(id,rgba,wide,tall,format,false,unk,true,[&] {
        g_origDrawSetTextureRGBAEx(self,id,rgba,wide,tall,format,unk);
    });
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
    if (!vt || !vt[22] || !vt[26]) return;

    // Public win64 has a -4 slot shift relative to the x86-64 beta.
    //   On public win64, vt[26] is a `ret 0` stub (0xC3) and vt[22] is DrawPrintText (`mov [rsp+0x20], r9d`).
    const auto* vt22 = reinterpret_cast<const uint8_t*>(vt[22]);
    const auto* vt26 = reinterpret_cast<const uint8_t*>(vt[26]);
    bool isPublic = (vt26[0] == 0xC3) ||
                    (vt22[0] == 0x44 && vt22[1] == 0x89 && vt22[2] == 0x4C && vt22[3] == 0x24 && vt22[4] == 0x20);
    int shift = isPublic ? -4 : 0;

    int sTexFile = 34  + shift;
    int sTexRGBA = 35  + shift;
    int sDelTex  = 40  + shift;
    int sFontSet = 71  + shift;
    int sCharW   = 79  + shift;
    int sTextSz  = 80  + shift;
    int sRGBAEx  = 124 + shift;

    auto patchSlot = [&](int slot, void* hookFn, void** origOut) -> bool {
        if (!vt[slot]) return false;
        DWORD oldProt = 0;
        if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) return false;
        *origOut = vt[slot];
        vt[slot] = hookFn;
        VirtualProtect(&vt[slot], sizeof(void*), oldProt, &oldProt);
        return true;
    };

    // A metric cache without its invalidator would be incorrect. Likewise
    // keep every RGBA wrapper in passthrough if any dependent hook fails.
    const bool fonts = patchSlot(sFontSet,reinterpret_cast<void*>(Hook_SetFontGlyphSet),
                                reinterpret_cast<void**>(&g_origSetFontGlyphSet));
    const bool chars = fonts && patchSlot(sCharW,reinterpret_cast<void*>(Hook_GetCharacterWidth),
                                          reinterpret_cast<void**>(&g_origGetCharacterWidth));
    const bool labels = fonts && patchSlot(sTextSz,reinterpret_cast<void*>(Hook_GetTextSize),
                                           reinterpret_cast<void**>(&g_origGetTextSize));
    const bool uploads = g_cfg.preset!=TurboPreset::Quality &&
        patchSlot(sTexFile,reinterpret_cast<void*>(Hook_DrawSetTextureFile),reinterpret_cast<void**>(&g_origDrawSetTextureFile)) &&
        patchSlot(sDelTex,reinterpret_cast<void*>(Hook_DeleteTextureByID),reinterpret_cast<void**>(&g_origDeleteTextureByID)) &&
        patchSlot(sTexRGBA,reinterpret_cast<void*>(Hook_DrawSetTextureRGBA),reinterpret_cast<void**>(&g_origDrawSetTextureRGBA)) &&
        patchSlot(sRGBAEx,reinterpret_cast<void*>(Hook_DrawSetTextureRGBAEx),reinterpret_cast<void**>(&g_origDrawSetTextureRGBAEx));
    g_uploadReady.store(uploads,std::memory_order_release);
    g_surfHooked.store(true,std::memory_order_release);
    TurboLog("SurfaceTurbo | fonts=%d chars=%d labels=%d rgba=%d",fonts,chars,labels,uploads);
}

void SurfaceTurbo_OnReset() {
    g_fontGen.fetch_add(1,std::memory_order_release);
    g_fontReset.fetch_add(1,std::memory_order_release);
    g_rgbaGen.fetch_add(1,std::memory_order_release);
}

void SurfaceTurbo_Shutdown() {
    g_uploadReady.store(false,std::memory_order_release);
    SurfaceTurbo_OnReset();
}
