#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <d3d9.h>

#include "config.h"
#include "ui_text.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Global HUD Telemetry State (written lock-free by WorkshopTurbo & EnginePatch)
// ---------------------------------------------------------------------------
WorkshopHudState g_hud;

namespace {

static constexpr int kHudW = 448; // Sleek modern glass card flush above LoadingDialogGMod.res
static constexpr int kHudH = 156;
static constexpr int kSparkSamples = 36;

struct HudVertex {
    float    x, y, z, rhw;
    D3DCOLOR color;
    float    u, v;
};
static constexpr DWORD kHudFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

static inline uint32_t ARGB(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

static inline uint32_t BlendPixel(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return dst;
    if (sa == 255) return ARGB(255, sr, sg, sb);
    uint32_t da  = (dst >> 24) & 0xFF;
    uint32_t dr  = (dst >> 16) & 0xFF;
    uint32_t dg  = (dst >> 8)  & 0xFF;
    uint32_t db  =  dst        & 0xFF;
    uint32_t inv = 255 - sa;
    uint32_t outR = (uint32_t(sr) * sa + dr * inv + 127) / 255;
    uint32_t outG = (uint32_t(sg) * sa + dg * inv + 127) / 255;
    uint32_t outB = (uint32_t(sb) * sa + db * inv + 127) / 255;
    uint32_t outA = sa + (da * inv + 127) / 255;
    return ARGB(static_cast<uint8_t>(std::min<uint32_t>(outA, 255)),
                static_cast<uint8_t>(std::min<uint32_t>(outR, 255)),
                static_cast<uint8_t>(std::min<uint32_t>(outG, 255)),
                static_cast<uint8_t>(std::min<uint32_t>(outB, 255)));
}

static inline uint8_t LerpU8(uint8_t a, uint8_t b, float t) {
    float v = float(a) + (float(b) - float(a)) * std::clamp(t, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::clamp(int(v + 0.5f), 0, 255));
}

// ---------------------------------------------------------------------------
// Software RGBA Canvas + Antialiased Segoe UI Compositor
// ---------------------------------------------------------------------------
struct Canvas {
    uint32_t  pixels[kHudW * kHudH];
    HDC       textDc    = nullptr;
    HBITMAP   textBmp   = nullptr;
    HBITMAP   oldBmp    = nullptr;
    uint32_t* textBits  = nullptr;
    HFONT     fontTitle = nullptr;
    HFONT     fontBig   = nullptr;
    HFONT     fontMed   = nullptr;
    HFONT     fontSmall = nullptr;
    HFONT     fontTag   = nullptr;

    void InitGdi() {
        if (textDc) return;
        textDc = CreateCompatibleDC(nullptr);
        if (!textDc) return;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kHudW;
        bmi.bmiHeader.biHeight      = -kHudH;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        textBmp = CreateDIBSection(textDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&textBits), nullptr, 0);
        if (textBmp) oldBmp = static_cast<HBITMAP>(SelectObject(textDc, textBmp));
        SetBkMode(textDc, TRANSPARENT);
        SetTextColor(textDc, RGB(255, 255, 255));

        auto mkFont = [](int px, int weight) -> HFONT {
            return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        };
        fontTitle = mkFont(13, FW_BOLD);
        fontBig   = mkFont(17, FW_BOLD);
        fontMed   = mkFont(12, FW_SEMIBOLD);
        fontSmall = mkFont(11, FW_NORMAL);
        fontTag   = mkFont(10, FW_BOLD);
    }

    void ShutdownGdi() {
        if (textDc) {
            if (oldBmp) SelectObject(textDc, oldBmp);
            if (textBmp) DeleteObject(textBmp);
            if (fontTitle) DeleteObject(fontTitle);
            if (fontBig)   DeleteObject(fontBig);
            if (fontMed)   DeleteObject(fontMed);
            if (fontSmall) DeleteObject(fontSmall);
            if (fontTag)   DeleteObject(fontTag);
            DeleteDC(textDc);
            textDc = nullptr; textBmp = nullptr; oldBmp = nullptr; textBits = nullptr;
            fontTitle = fontBig = fontMed = fontSmall = fontTag = nullptr;
        }
    }

    void Clear() { std::memset(pixels, 0, sizeof(pixels)); }

    inline void PutBlend(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || x >= kHudW || y < 0 || y >= kHudH) return;
        pixels[y * kHudW + x] = BlendPixel(pixels[y * kHudW + x], r, g, b, a);
    }

    void FillRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kHudW, x + w), y1 = std::min(kHudH, y + h);
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = pixels + py * kHudW;
            for (int px = x0; px < x1; ++px) row[px] = BlendPixel(row[px], r, g, b, a);
        }
    }

    void FillGradientH(int x, int y, int w, int h,
                       uint8_t r0, uint8_t g0, uint8_t b0,
                       uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a) {
        if (w <= 0 || h <= 0) return;
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kHudW, x + w), y1 = std::min(kHudH, y + h);
        float denom = (w > 1) ? float(w - 1) : 1.0f;
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = pixels + py * kHudW;
            for (int px = x0; px < x1; ++px) {
                float t = float(px - x) / denom;
                row[px] = BlendPixel(row[px], LerpU8(r0, r1, t), LerpU8(g0, g1, t), LerpU8(b0, b1, t), a);
            }
        }
    }

    void FillGradientV(int x, int y, int w, int h,
                       uint8_t r0, uint8_t g0, uint8_t b0, uint8_t a0,
                       uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a1) {
        if (w <= 0 || h <= 0) return;
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kHudW, x + w), y1 = std::min(kHudH, y + h);
        float denom = (h > 1) ? float(h - 1) : 1.0f;
        for (int py = y0; py < y1; ++py) {
            float t = float(py - y) / denom;
            uint8_t r = LerpU8(r0, r1, t), g = LerpU8(g0, g1, t), b = LerpU8(b0, b1, t), a = LerpU8(a0, a1, t);
            uint32_t* row = pixels + py * kHudW;
            for (int px = x0; px < x1; ++px) row[px] = BlendPixel(row[px], r, g, b, a);
        }
    }

    void StrokeRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        FillRect(x, y, w, 1, r, g, b, a);
        FillRect(x, y + h - 1, w, 1, r, g, b, a);
        FillRect(x, y + 1, 1, std::max(0, h - 2), r, g, b, a);
        FillRect(x + w - 1, y + 1, 1, std::max(0, h - 2), r, g, b, a);
    }

    void FillCircle(float cx, float cy, float radius, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, int(std::floor(cx - radius - 1.0f)));
        int x1 = std::min(kHudW - 1, int(std::ceil(cx + radius + 1.0f)));
        int y0 = std::max(0, int(std::floor(cy - radius - 1.0f)));
        int y1 = std::min(kHudH - 1, int(std::ceil(cy + radius + 1.0f)));
        for (int py = y0; py <= y1; ++py) {
            for (int px = x0; px <= x1; ++px) {
                float dx = (px + 0.5f) - cx, dy = (py + 0.5f) - cy;
                float cov = std::clamp(radius + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
                if (cov > 0.0f) PutBlend(px, py, r, g, b, static_cast<uint8_t>(a * cov));
            }
        }
    }

    void ApplyRoundedCorners(int rad) {
        for (int py = 0; py < rad; ++py) {
            for (int px = 0; px < rad; ++px) {
                float dx = float(rad) - (px + 0.5f), dy = float(rad) - (py + 0.5f);
                float cov = std::clamp(float(rad) + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
                auto sc = [cov](uint32_t& p) {
                    uint8_t a = static_cast<uint8_t>(((p >> 24) & 0xFF) * cov);
                    p = (p & 0x00FFFFFFu) | (uint32_t(a) << 24);
                };
                sc(pixels[py * kHudW + px]);
                sc(pixels[py * kHudW + (kHudW - 1 - px)]);
                sc(pixels[(kHudH - 1 - py) * kHudW + px]);
                sc(pixels[(kHudH - 1 - py) * kHudW + (kHudW - 1 - px)]);
            }
        }
    }

    void DrawTextMask(HFONT font, const wchar_t* text, int x, int y, int w, int h,
                      UINT alignFlags, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        if (!textDc || !textBits || !text || !text[0]) return;
        int x0 = std::clamp(x, 0, kHudW), y0 = std::clamp(y, 0, kHudH);
        int x1 = std::clamp(x + w, 0, kHudW), y1 = std::clamp(y + h, 0, kHudH);
        if (x1 <= x0 || y1 <= y0) return;

        for (int py = y0; py < y1; ++py) {
            std::memset(textBits + py * kHudW + x0, 0, size_t(x1 - x0) * 4);
        }
        HFONT prev = static_cast<HFONT>(SelectObject(textDc, font));
        RECT rc = { x, y, x + w, y + h };
        DrawTextW(textDc, text, -1, &rc, DT_SINGLELINE | DT_NOPREFIX | alignFlags);
        SelectObject(textDc, prev);
        GdiFlush();

        for (int py = y0; py < y1; ++py) {
            const uint32_t* sr = textBits + py * kHudW;
            uint32_t*       dr = pixels   + py * kHudW;
            for (int px = x0; px < x1; ++px) {
                uint32_t cov = sr[px] & 0xFFu;
                if (cov > 0) {
                    dr[px] = BlendPixel(dr[px], r, g, b, static_cast<uint8_t>((cov * a + 127) / 255));
                }
            }
        }
    }
};

// ---------------------------------------------------------------------------
// Real-Time Physical Network Throughput Sampler (zero VPN double-counting)
// ---------------------------------------------------------------------------
struct NetSampler {
    bool     initialized = false;
    uint64_t lastBytes   = 0;
    uint64_t lastTickMs  = 0;
    uint64_t linkBps     = 0;
    double   smoothMBps  = 0.0;
    double   peakMbps    = 0.0;
    float    spark[kSparkSamples] = {};
    int      sparkHead   = 0;

    bool ReadPhysicalInOctets(uint64_t& outBytes, uint64_t& outLinkBps) {
        PMIB_IF_TABLE2 tbl = nullptr;
        if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return false;

        uint64_t hwBytes = 0, hwLink = 0, fbBytes = 0, fbLink = 0;
        for (ULONG i = 0; i < tbl->NumEntries; ++i) {
            const MIB_IF_ROW2& row = tbl->Table[i];
            if (row.OperStatus != IfOperStatusUp || row.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (row.InterfaceAndOperStatusFlags.HardwareInterface) {
                hwBytes += row.InOctets;
                if (row.ReceiveLinkSpeed > hwLink && row.ReceiveLinkSpeed < 100000000000ULL) hwLink = row.ReceiveLinkSpeed;
            } else if ((row.Type == IF_TYPE_ETHERNET_CSMACD || row.Type == IF_TYPE_IEEE80211) &&
                       row.TunnelType == TUNNEL_TYPE_NONE) {
                fbBytes += row.InOctets;
                if (row.ReceiveLinkSpeed > fbLink && row.ReceiveLinkSpeed < 100000000000ULL) fbLink = row.ReceiveLinkSpeed;
            }
        }
        FreeMibTable(tbl);

        if (hwBytes > 0 || hwLink > 0) { outBytes = hwBytes; outLinkBps = hwLink; return true; }
        outBytes = fbBytes; outLinkBps = fbLink;
        return (fbBytes > 0 || fbLink > 0);
    }

    void Sample(uint64_t nowMs) {
        uint64_t curBytes = 0, curLink = 0;
        if (!ReadPhysicalInOctets(curBytes, curLink)) return;
        if (curLink > 0) linkBps = curLink;
        if (!initialized || nowMs-lastTickMs>3000 || curBytes<lastBytes) {
            smoothMBps=peakMbps=0;
            sparkHead=0;
            std::fill(std::begin(spark),std::end(spark),0.f);
            initialized = true; lastBytes = curBytes; lastTickMs = nowMs; return;
        }
        uint64_t dtMs = nowMs - lastTickMs;
        if (dtMs < 150) return;

        double instMBps = (curBytes >= lastBytes)
            ? double(curBytes - lastBytes) / (1048576.0 * (double(dtMs) / 1000.0))
            : 0.0;
        lastBytes = curBytes;
        lastTickMs = nowMs;
        smoothMBps = (instMBps < 0.01 && smoothMBps < 0.05) ? 0.0 : (smoothMBps * 0.40 + instMBps * 0.60);
        double curMbps = smoothMBps * 8.0;
        if (curMbps > peakMbps) peakMbps = curMbps;
        spark[sparkHead] = static_cast<float>(smoothMBps);
        sparkHead = (sparkHead + 1) % kSparkSamples;
    }

    double GetScaleMbps() const {
        if (g_cfg.net_speed_mbps > 0) return double(g_cfg.net_speed_mbps);
        double nicMbps = (linkBps > 0) ? (double(linkBps) / 1000000.0) : 1000.0;
        double tier = 100.0;
        if (peakMbps > 1050.0)     tier = 2500.0;
        else if (peakMbps > 520.0) tier = 1000.0;
        else if (peakMbps > 260.0) tier = 500.0;
        else if (peakMbps > 105.0) tier = 250.0;
        return std::min(tier, std::max(100.0, nicMbps));
    }
};

// Only the existing watcher touches IP Helper. Present requests a refresh
// when the panel paints and can reuse the last complete sample without waiting.
struct Throughput {
    std::atomic<bool> wanted{false};
    SRWLOCK lock=SRWLOCK_INIT;
    NetSampler current{}, published{};
    void update() {
        if (!wanted.exchange(false,std::memory_order_acq_rel)) return;
        current.Sample(GetTickCount64());
        AcquireSRWLockExclusive(&lock);
        published=current;
        ReleaseSRWLockExclusive(&lock);
    }
    void request(NetSampler& out) {
        wanted.store(true,std::memory_order_release);
        if (!TryAcquireSRWLockShared(&lock)) return;
        out=published;
        ReleaseSRWLockShared(&lock);
    }
};
static Throughput throughput;

enum class HudPhase { Ready = 0, Workshop = 1, Lua = 2, FastDL = 3 };

struct LoadingHudRenderer {
    IDirect3DDevice9*     device        = nullptr;
    IDirect3DTexture9*    tex           = nullptr;
    IDirect3DStateBlock9* stateBlock    = nullptr;
    Canvas                canvas{};
    NetSampler            net{};

    uint64_t lastPaintMs      = 0;
    uint64_t lastExtBytes     = 0;
    uint64_t lastExtTickMs    = 0;
    double   smoothExtMBps    = 0.0;
    uint32_t lastLuaDone      = 0;
    uint64_t lastLuaTickMs    = 0;
    double   smoothLuaFps     = 0.0;
    uint64_t workerHoldUntil[16] = {};
    uint64_t luaHoldUntil[8]     = {};

    void ReleaseD3D() {
        if (tex)        { tex->Release();        tex = nullptr; }
        if (stateBlock) { stateBlock->Release(); stateBlock = nullptr; }
        device = nullptr;
    }

    bool EnsureResources(IDirect3DDevice9* dev) {
        if (device != dev) { ReleaseD3D(); device = dev; }
        canvas.InitGdi();
        if (!canvas.textDc || !canvas.textBits || !canvas.oldBmp || canvas.oldBmp==HGDI_ERROR) {
            canvas.ShutdownGdi();
            return false;
        }
        if (!tex) {
            if (FAILED(dev->CreateTexture(kHudW, kHudH, 1, D3DUSAGE_DYNAMIC,
                                          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr)) || !tex) return false;
            lastPaintMs = 0;
        }
        if (!stateBlock) {
            if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &stateBlock)) || !stateBlock) return false;
        }
        return true;
    }

    bool UpdateAndPaint(uint64_t nowMs) {
        throughput.request(net);

        // Extraction MB/s EMA
        uint64_t curExtBytes = g_hud.extract_bytes_out.load(std::memory_order_relaxed);
        if (lastExtTickMs == 0) {
            lastExtTickMs = nowMs; lastExtBytes = curExtBytes;
        } else {
            uint64_t dtMs = nowMs - lastExtTickMs;
            if (dtMs >= 150) {
                double instExt = (curExtBytes >= lastExtBytes)
                    ? double(curExtBytes - lastExtBytes) / (1048576.0 * (double(dtMs) / 1000.0)) : 0.0;
                lastExtBytes = curExtBytes; lastExtTickMs = nowMs;
                smoothExtMBps = (instExt < 0.05 && smoothExtMBps < 0.2) ? 0.0 : (smoothExtMBps * 0.35 + instExt * 0.65);
            }
        }

        // Workshop workers
        uint32_t rawMask = g_hud.extract_workers_mask.load(std::memory_order_relaxed);
        int totalWorkers = static_cast<int>(g_hud.extract_workers_total.load(std::memory_order_relaxed));
        if (totalWorkers <= 0) {
            SYSTEM_INFO si{}; GetSystemInfo(&si);
            totalWorkers = std::clamp(int(si.dwNumberOfProcessors) > 2 ? int(si.dwNumberOfProcessors) - 2 : 4, 4, 12);
        }
        totalWorkers = std::clamp(totalWorkers, 1, 16);

        uint32_t visMask = 0;
        int activeVisCount = 0;
        for (int i = 0; i < totalWorkers; ++i) {
            if (rawMask & (1u << i)) workerHoldUntil[i] = nowMs + 350;
            if (nowMs < workerHoldUntil[i]) { visMask |= (1u << i); ++activeVisCount; }
        }

        uint32_t qRem    = g_hud.queue_remaining.load(std::memory_order_relaxed);
        uint32_t qTotal  = g_hud.session_total.load(std::memory_order_relaxed);
        uint32_t dlAct   = g_hud.dl_active.load(std::memory_order_relaxed);
        uint32_t dlPend  = g_hud.dl_pending.load(std::memory_order_relaxed);
        uint32_t extQ    = g_hud.extract_queue_size.load(std::memory_order_relaxed);
        uint32_t extDone = g_hud.session_extracted.load(std::memory_order_relaxed);

        // Lua download & async writer telemetry
        uint64_t luaTick    = g_hud.lua_last_tick.load(std::memory_order_relaxed);
        uint32_t luaDone    = g_hud.lua_done.load(std::memory_order_relaxed);
        uint32_t luaTotal   = g_hud.lua_total.load(std::memory_order_relaxed);
        uint32_t luaCacheQ  = g_hud.lua_cache_queue_size.load(std::memory_order_relaxed);
        uint32_t luaSaved   = g_hud.lua_cache_written.load(std::memory_order_relaxed);
        uint32_t luaMaskRaw = g_hud.lua_cache_workers_mask.load(std::memory_order_relaxed);
        int      luaWorkers = std::clamp(static_cast<int>(g_hud.lua_cache_workers_total.load(std::memory_order_relaxed)), 6, 8);
        uint64_t specLua    = std::max<uint64_t>(
            g_hud.lua_spec_ready.load(std::memory_order_relaxed),
            g_stats.lua_spec_unpacked.load(std::memory_order_relaxed));
        uint64_t fastDlCnt  = g_stats.fastdl_prefetched.load(std::memory_order_relaxed);

        if (lastLuaTickMs == 0) {
            lastLuaTickMs = nowMs; lastLuaDone = luaDone;
        } else {
            uint64_t dtMs = nowMs - lastLuaTickMs;
            if (dtMs >= 150) {
                double instFps = (luaDone >= lastLuaDone)
                    ? double(luaDone - lastLuaDone) / (double(dtMs) / 1000.0) : 0.0;
                lastLuaDone = luaDone; lastLuaTickMs = nowMs;
                smoothLuaFps = (instFps < 0.2 && smoothLuaFps < 0.5) ? 0.0 : (smoothLuaFps * 0.4 + instFps * 0.6);
            }
        }

        uint32_t luaVisMask = 0;
        int luaActiveVis = 0;
        for (int i = 0; i < luaWorkers; ++i) {
            if (luaMaskRaw & (1u << i)) luaHoldUntil[i] = nowMs + 350;
            if (nowMs < luaHoldUntil[i]) { luaVisMask |= (1u << i); ++luaActiveVis; }
        }

        // Smart Phase Priority: active Lua stream ALWAYS takes priority over stale Workshop!
        bool luaActive = (luaTick > 0 && nowMs >= luaTick && (nowMs - luaTick < 2500)) ||
                         luaActiveVis > 0 || luaCacheQ > 0;
        HudPhase phase = HudPhase::Ready;
        if (luaActive && (luaTotal > 0 || luaActiveVis > 0 || luaCacheQ > 0)) {
            phase = HudPhase::Lua;
        } else if (qRem > 0 || activeVisCount > 0 || extQ > 0) {
            phase = HudPhase::Workshop;
        } else if (fastDlCnt > 0 && !g_hud.in_world.load(std::memory_order_relaxed)) {
            phase = HudPhase::FastDL;
        }

        // Dynamic phase palette (accent start -> end)
        uint8_t aR0 = 14, aG0 = 165, aB0 = 233, aR1 = 168, aG1 = 85, aB1 = 247; // Cyan -> Violet (Workshop)
        uint8_t bdrR = 56, bdrG = 189, bdrB = 248;
        if (phase == HudPhase::Lua) {
            aR0 = 16;  aG0 = 185; aB0 = 129; aR1 = 56;  aG1 = 189; aB1 = 248; // Emerald -> Cyan
            bdrR = 52; bdrG = 211; bdrB = 153;
        } else if (phase == HudPhase::FastDL) {
            aR0 = 245; aG0 = 158; aB0 = 11;  aR1 = 250; aG1 = 204; aB1 = 21;  // Amber -> Gold
            bdrR = 251; bdrG = 191; bdrB = 36;
        }

        // -------------------------------------------------------------------
        // Paint GModTurbo v5.0 Obsidian Glass Card (448 x 156)
        // -------------------------------------------------------------------
        canvas.Clear();

        // Deep obsidian backdrop + subtle top ambient wash + crisp outer border + 2px phase neon bar
        canvas.FillRect(0, 0, kHudW, kHudH, 10, 15, 26, 242);
        canvas.FillGradientV(1, 3, kHudW - 2, 34, aR0, aG0, aB0, 22, 10, 15, 26, 0);
        canvas.StrokeRect(0, 0, kHudW, kHudH, bdrR, bdrG, bdrB, 96);
        canvas.FillGradientH(1, 1, kHudW - 2, 2, aR0, aG0, aB0, aR1, aG1, aB1, 255);

        // Header Row (y = 6..32)
        float pulse = 0.60f + 0.40f * std::sin(float(nowMs % 1400) * (6.283185f / 1400.0f));
        bool busy = (phase != HudPhase::Ready);
        if (busy) {
            canvas.FillCircle(17.0f, 18.0f, 6.2f, bdrR, bdrG, bdrB, static_cast<uint8_t>(75 * pulse));
            canvas.FillCircle(17.0f, 18.0f, 3.2f, bdrR, bdrG, bdrB, 255);
        } else {
            canvas.FillCircle(17.0f, 18.0f, 3.2f, 56, 189, 248, 220);
        }

        canvas.DrawTextMask(canvas.fontTitle, L"GMod Turbo", 29, 10, 96, 16, DT_LEFT | DT_VCENTER, 248, 250, 252);

        // Crisp v5.0 pill badge
        canvas.FillRect(122, 10, 38, 16, 18, 34, 56, 240);
        canvas.StrokeRect(122, 10, 38, 16, bdrR, bdrG, bdrB, 145);
        canvas.DrawTextMask(canvas.fontTag, L"7.0", 122, 10, 38, 16, DT_CENTER | DT_VCENTER, bdrR, bdrG, bdrB);

        // Elapsed join stopwatch (e.g. "4.2s")
        uint64_t connTick = g_hud.connect_start_tick.load(std::memory_order_relaxed);
        if (busy && connTick > 0 && nowMs >= connTick && (nowMs - connTick) < 300000ULL) {
            wchar_t tBuf[24];
            _snwprintf(tBuf, 24, ui::tr(L"%.1fs",L"%.1f с"), double(nowMs - connTick) / 1000.0);
            canvas.DrawTextMask(canvas.fontSmall, tBuf, 232, 10, 52, 16, DT_RIGHT | DT_VCENTER, 148, 163, 184);
        }

        // Right Phase Pill (x=290..436)
        wchar_t pillBuf[64];
        if (phase == HudPhase::Lua) {
            if (luaTotal > 0) _snwprintf(pillBuf, 64, L"LUA  %u / %u", std::min(luaDone, luaTotal), luaTotal);
            else              _snwprintf(pillBuf, 64, ui::tr(L"LUA CACHE  %u",L"КЭШ LUA  %u"), luaSaved);
            canvas.FillRect(290, 9, 146, 18, 14, 40, 36, 235);
            canvas.StrokeRect(290, 9, 146, 18, 52, 211, 153, 145);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 290, 9, 146, 18, DT_CENTER | DT_VCENTER, 110, 231, 183);
        } else if (phase == HudPhase::Workshop) {
            if (qTotal > 0 && qRem > 0) {
                uint32_t done = (qTotal >= qRem) ? (qTotal - qRem) : 0;
                _snwprintf(pillBuf, 64, ui::tr(L"WORKSHOP  %u / %u",L"МАСТЕРСКАЯ  %u / %u"), done, qTotal);
            } else {
                _snwprintf(pillBuf, 64, ui::tr(L"UNPACKING  +%u",L"РАСПАКОВКА  +%u"), extQ);
            }
            canvas.FillRect(290, 9, 146, 18, 18, 32, 54, 235);
            canvas.StrokeRect(290, 9, 146, 18, 56, 189, 248, 140);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 290, 9, 146, 18, DT_CENTER | DT_VCENTER, 125, 211, 252);
        } else if (phase == HudPhase::FastDL) {
            _snwprintf(pillBuf, 64, L"FASTDL  +%llu", (unsigned long long)fastDlCnt);
            canvas.FillRect(290, 9, 146, 18, 48, 34, 12, 235);
            canvas.StrokeRect(290, 9, 146, 18, 251, 191, 36, 145);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 290, 9, 146, 18, DT_CENTER | DT_VCENTER, 253, 224, 71);
        } else {
            canvas.FillRect(318, 9, 118, 18, 18, 28, 44, 225);
            canvas.StrokeRect(318, 9, 118, 18, 100, 116, 139, 105);
            canvas.DrawTextMask(canvas.fontTag, ui::tr(L"TURBO READY",L"ГОТОВО"), 318, 9, 118, 18, DT_CENTER | DT_VCENTER, 148, 163, 184);
        }

        canvas.FillRect(12, 33, kHudW - 24, 1, 148, 163, 184, 38);

        // -------------------------------------------------------------------
        // Section 1: Active Phase Progress Bar + Speed + Live ETA (y = 38..66)
        // -------------------------------------------------------------------
        double phasePct = 0.0;
        wchar_t phaseLabel[48]{};
        wcscpy(phaseLabel,ui::tr(L"LOADING",L"ЗАГРУЗКА"));
        wchar_t phaseSpeed[64] = L"";
        wchar_t phaseEta[32]   = L"";

        if (phase == HudPhase::Lua) {
            wcscpy(phaseLabel, ui::tr(L"LUA SYNC",L"ФАЙЛЫ LUA"));
            if (luaTotal > 0) {
                phasePct = std::clamp(100.0 * double(std::min(luaDone, luaTotal)) / double(luaTotal), 0.0, 100.0);
                if (smoothLuaFps >= 1.0 && luaDone < luaTotal) {
                    double etaSec = double(luaTotal - luaDone) / smoothLuaFps;
                    if (etaSec >= 1.0 && etaSec < 600.0) _snwprintf(phaseEta, 32, ui::tr(L"~%.0fs left",L"осталось ~%.0f с"), etaSec);
                }
            }
            if (smoothLuaFps >= 0.5) _snwprintf(phaseSpeed, 64, ui::tr(L"%.0f files/s",L"%.0f файл/с"), smoothLuaFps);
            else                     wcscpy(phaseSpeed, ui::tr(L"ASYNC PIPELINE",L"ПОДГОТОВКА"));
        } else if (phase == HudPhase::Workshop) {
            wcscpy(phaseLabel, ui::tr(L"WORKSHOP",L"МАСТЕРСКАЯ"));
            if (qTotal > 0) {
                uint32_t done = (qTotal >= qRem) ? (qTotal - qRem) : 0;
                phasePct = std::clamp(100.0 * double(done) / double(qTotal), 0.0, 100.0);
            }
            if (smoothExtMBps >= 0.1) _snwprintf(phaseSpeed, 64, ui::tr(L"Unpack %.1f MB/s",L"Распаковка %.1f МБ/с"), smoothExtMBps);
            else if (dlAct > 0)       _snwprintf(phaseSpeed, 64, ui::tr(L"%u active DL",L"Загрузок: %u"), dlAct);
            else                      wcscpy(phaseSpeed, ui::tr(L"HYPER-MOUNT",L"МОНТИРОВАНИЕ"));
        } else if (phase == HudPhase::FastDL) {
            wcscpy(phaseLabel, L"FASTDL 8x");
            phasePct = 100.0;
            _snwprintf(phaseSpeed, 64, ui::tr(L"%llu prefetched",L"Загружено: %llu"), (unsigned long long)fastDlCnt);
        } else {
            wcscpy(phaseLabel, ui::tr(L"IDLE",L"ОЖИДАНИЕ"));
            wcscpy(phaseSpeed, ui::tr(L"Ctrl+F11 to unpin",L"Скрыть Ctrl+F11"));
        }

        canvas.DrawTextMask(canvas.fontTag,   phaseLabel, 14, 39, 74, 15, DT_LEFT | DT_VCENTER, bdrR, bdrG, bdrB);
        canvas.DrawTextMask(canvas.fontMed,   phaseSpeed, 90, 38, 165, 16, DT_LEFT | DT_VCENTER, 226, 232, 240);
        if (phaseEta[0]) {
            canvas.DrawTextMask(canvas.fontSmall, phaseEta, 260, 39, 118, 15, DT_RIGHT | DT_VCENTER, 148, 163, 184);
        }
        wchar_t pctBuf[16];
        _snwprintf(pctBuf, 16, L"%d%%", static_cast<int>(phasePct + 0.5));
        canvas.DrawTextMask(canvas.fontTitle, pctBuf, 384, 38, 52, 16, DT_RIGHT | DT_VCENTER, 248, 250, 252);

        // Sleek 8px gradient progress bar (x=14..434, y=57..65)
        constexpr int kBarX = 14, kBarY = 57, kBarW = 420, kBarH = 8;
        canvas.FillRect(kBarX, kBarY, kBarW, kBarH, 20, 30, 48, 245);
        canvas.StrokeRect(kBarX, kBarY, kBarW, kBarH, 51, 65, 85, 90);
        int fillW = static_cast<int>(std::round(double(kBarW - 2) * (phasePct / 100.0)));
        if (fillW > 0) {
            canvas.FillGradientH(kBarX + 1, kBarY + 1, fillW, kBarH - 2, aR0, aG0, aB0, aR1, aG1, aB1, 255);
            canvas.FillRect(kBarX + 1, kBarY + 1, fillW, 1, 248, 250, 252, 115);
        }

        canvas.FillRect(12, 71, kHudW - 24, 1, 148, 163, 184, 34);

        // -------------------------------------------------------------------
        // Section 2: Network Speed + Filled Area-Sparkline (y = 76..110)
        // -------------------------------------------------------------------
        double netMBps   = net.smoothMBps;
        double netMbps   = netMBps * 8.0;
        double scaleMbps = net.GetScaleMbps();

        canvas.DrawTextMask(canvas.fontTag, ui::tr(L"NET",L"СЕТЬ"), 14, 79, 34, 15, DT_LEFT | DT_VCENTER, 56, 189, 248);
        wchar_t netMain[48], netSub[48];
        _snwprintf(netMain, 48, ui::tr(L"%.1f MB/s",L"%.1f МБ/с"), netMBps);
        _snwprintf(netSub,  48, ui::tr(L"%.0f Mbps",L"%.0f Мбит/с"), netMbps);
        canvas.DrawTextMask(canvas.fontBig,   netMain, 48, 76, 118, 20, DT_LEFT | DT_VCENTER, 248, 250, 252);
        canvas.DrawTextMask(canvas.fontSmall, netSub,  166, 79, 86, 15, DT_LEFT | DT_VCENTER, 148, 163, 184);

        wchar_t scaleTag[16], netMeta[96];
        if (scaleMbps >= 1000.0) _snwprintf(scaleTag, 16, L"%.0fG", scaleMbps / 1000.0);
        else                     _snwprintf(scaleTag, 16, L"%.0fM", scaleMbps);
        if (phase == HudPhase::Lua) {
            _snwprintf(netMeta, 96, ui::tr(L"CNetChan %.1fM | Split %dK | %dx MTU %d",L"CNetChan %.1fМ | Пакеты %dК | %dx MTU %d"),
                       double(g_cfg.net_rate) / (1024.0 * 1024.0),
                       g_cfg.net_splitpacket_maxrate / 1024,
                       g_cfg.net_splitrate,
                       g_cfg.net_maxroutable);
        } else {
            _snwprintf(netMeta, 96, ui::tr(L"DL: %u  |  FIFO: %u  |  FastDL: %llu  |  %ls",L"Загрузка: %u  |  FIFO: %u  |  FastDL: %llu  |  %ls"),
                       dlAct, dlPend, (unsigned long long)fastDlCnt, scaleTag);
        }
        canvas.DrawTextMask(canvas.fontSmall, netMeta, 14, 97, 276, 14, DT_LEFT | DT_VCENTER, 148, 163, 184);

        // Filled Area-Sparkline Chart (x=298..434, y=77..108)
        constexpr int kSpX = 298, kSpY = 77, kSpW = 136, kSpH = 31;
        canvas.FillRect(kSpX, kSpY, kSpW, kSpH, 14, 22, 36, 235);
        canvas.StrokeRect(kSpX, kSpY, kSpW, kSpH, 51, 65, 85, 115);
        // Subtle 50% horizontal guide line
        canvas.FillRect(kSpX + 1, kSpY + kSpH / 2, kSpW - 2, 1, 71, 85, 105, 45);

        float spMax = 0.0f;
        for (int i = 0; i < kSparkSamples; ++i) if (net.spark[i] > spMax) spMax = net.spark[i];
        spMax = std::max(spMax * 1.15f, 1.0f);

        for (int px = 1; px < kSpW - 1; ++px) {
            float pos = float(px - 1) / float(kSpW - 3) * float(kSparkSamples - 1);
            int idx0 = int(pos);
            int idx1 = std::min(idx0 + 1, kSparkSamples - 1);
            float frac = pos - float(idx0);
            float v0 = net.spark[(net.sparkHead + idx0) % kSparkSamples];
            float v1 = net.spark[(net.sparkHead + idx1) % kSparkSamples];
            float val = v0 + (v1 - v0) * frac;
            int barH = static_cast<int>(std::clamp(val / spMax, 0.0f, 1.0f) * float(kSpH - 4));
            if (barH > 0) {
                int topY = kSpY + kSpH - 1 - barH;
                canvas.FillGradientV(kSpX + px, topY, 1, barH, bdrR, bdrG, bdrB, 96, bdrR, bdrG, bdrB, 14);
                canvas.PutBlend(kSpX + px, topY, 224, 242, 254, 240);
            }
        }

        canvas.FillRect(12, 114, kHudW - 24, 1, 148, 163, 184, 34);

        // -------------------------------------------------------------------
        // Section 3: Parallel Worker Pool LEDs (y = 119..149)
        // -------------------------------------------------------------------
        if (phase == HudPhase::Lua) {
            canvas.DrawTextMask(canvas.fontTag, ui::tr(L"LUA ENGINE",L"КЭШ LUA"), 14, 120, 74, 14, DT_LEFT | DT_VCENTER, 52, 211, 153);
            wchar_t thrBuf[48], statBuf[64];
            _snwprintf(thrBuf,  48, ui::tr(L"WORKERS  %d / %d",L"ПОТОКИ  %d / %d"), luaActiveVis, luaWorkers);
            _snwprintf(statBuf, 64, ui::tr(L"DISK: %u  |  SPEC: %llu",L"ДИСК: %u  |  КЭШ: %llu"), luaSaved, (unsigned long long)specLua);
            canvas.DrawTextMask(canvas.fontSmall, statBuf, 94, 119, 198, 15, DT_LEFT | DT_VCENTER, 203, 213, 225);
            canvas.DrawTextMask(canvas.fontTag,   thrBuf,  302, 120, 132, 14, DT_RIGHT | DT_VCENTER,
                                luaActiveVis > 0 ? 110 : 100, luaActiveVis > 0 ? 231 : 116, luaActiveVis > 0 ? 183 : 139);

            constexpr int kLedX = 14, kLedY = 138, kLedTotalW = 420, kLedH = 9, kGap = 4;
            int cellW = std::max(10, (kLedTotalW - kGap * (luaWorkers - 1)) / luaWorkers);
            for (int i = 0; i < luaWorkers; ++i) {
                int cx = kLedX + i * (cellW + kGap);
                bool active = (luaVisMask & (1u << i)) != 0;
                if (active) {
                    canvas.FillGradientH(cx, kLedY, cellW, kLedH, 16, 185, 129, 56, 189, 248, 255);
                    canvas.FillRect(cx, kLedY, cellW, 1, 209, 250, 229, 185);
                } else {
                    canvas.FillRect(cx, kLedY, cellW, kLedH, 22, 32, 50, 235);
                    canvas.FillRect(cx, kLedY, cellW, 1, 51, 65, 85, 130);
                }
            }
        } else {
            canvas.DrawTextMask(canvas.fontTag, ui::tr(L"LZMA UNPACK",L"LZMA"), 14, 120, 82, 14, DT_LEFT | DT_VCENTER, 192, 132, 252);
            wchar_t thrBuf[48], statBuf[64];
            _snwprintf(thrBuf,  48, ui::tr(L"THREADS  %d / %d",L"ПОТОКИ  %d / %d"), activeVisCount, totalWorkers);
            _snwprintf(statBuf, 64, ui::tr(L"GMA: %u  |  Q: %u  |  SPEC: %llu",L"GMA: %u  |  ОЧЕРЕДЬ: %u  |  КЭШ: %llu"), extDone, extQ, (unsigned long long)specLua);
            canvas.DrawTextMask(canvas.fontSmall, statBuf, 100, 119, 196, 15, DT_LEFT | DT_VCENTER, 203, 213, 225);
            canvas.DrawTextMask(canvas.fontTag,   thrBuf,  302, 120, 132, 14, DT_RIGHT | DT_VCENTER,
                                activeVisCount > 0 ? 216 : 100, activeVisCount > 0 ? 180 : 116, activeVisCount > 0 ? 254 : 139);

            constexpr int kLedX = 14, kLedY = 138, kLedTotalW = 420, kLedH = 9, kGap = 3;
            int cellW = std::max(8, (kLedTotalW - kGap * (totalWorkers - 1)) / totalWorkers);
            for (int i = 0; i < totalWorkers; ++i) {
                int cx = kLedX + i * (cellW + kGap);
                bool active = (visMask & (1u << i)) != 0;
                if (active) {
                    canvas.FillGradientH(cx, kLedY, cellW, kLedH, 168, 85, 247, 56, 189, 248, 255);
                    canvas.FillRect(cx, kLedY, cellW, 1, 243, 232, 255, 185);
                } else {
                    canvas.FillRect(cx, kLedY, cellW, kLedH, 22, 32, 50, 235);
                    canvas.FillRect(cx, kLedY, cellW, 1, 51, 65, 85, 130);
                }
            }
        }

        canvas.ApplyRoundedCorners(6);

        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            auto* dst = static_cast<uint8_t*>(lr.pBits);
            for (int y = 0; y < kHudH; ++y) {
                std::memcpy(dst + y * lr.Pitch, canvas.pixels + y * kHudW, kHudW * 4);
            }
            return SUCCEEDED(tex->UnlockRect(0));
        }
        return false;
    }

    void Render(IDirect3DDevice9* dev) {
        auto hide = [this] { if (stateBlock || tex) ReleaseD3D(); };
        if (!dev || !g_cfg.show_loading_hud) return hide();

        bool pinned = g_hud.pinned_visible.load(std::memory_order_relaxed);

        // v5.0 Fix: Once player spawns in 3D world, NEVER allow the loading HUD to stay stuck on screen!
        if (!pinned && g_hud.in_world.load(std::memory_order_acquire)) {
            return hide();
        }

        uint64_t nowMs   = GetTickCount64();
        uint64_t lastAct = g_hud.last_active_tick.load(std::memory_order_relaxed);
        bool     busy    = (g_hud.queue_remaining.load(std::memory_order_relaxed) > 0) ||
                           (g_hud.extract_workers_mask.load(std::memory_order_relaxed) != 0) ||
                           (g_hud.extract_queue_size.load(std::memory_order_relaxed) > 0) ||
                           (g_hud.lua_cache_workers_mask.load(std::memory_order_relaxed) != 0) ||
                           (g_hud.lua_cache_queue_size.load(std::memory_order_relaxed) > 0);
        if (busy) {
            lastAct = nowMs;
            g_hud.last_active_tick.store(nowMs, std::memory_order_relaxed);
        }

        uint8_t fadeAlpha = 255;
        if (!pinned) {
            if (lastAct == 0) return hide();
            uint64_t idleMs = (nowMs >= lastAct) ? (nowMs - lastAct) : 0;
            if (idleMs >= 2000) return hide(); // Zero GPU overhead during normal gameplay!
            if (idleMs > 1400) {
                fadeAlpha = static_cast<uint8_t>(255.0 * (1.0 - double(idleMs - 1400) / 600.0));
                if (fadeAlpha < 4) return hide();
            }
        }

        IDirect3DSurface9* backBuf = nullptr;
        if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) return;

        D3DSURFACE_DESC bbDesc{};
        bool descOk = SUCCEEDED(backBuf->GetDesc(&bbDesc));
        if (!descOk || bbDesc.Width < 470 || bbDesc.Height < 260) {
            backBuf->Release();
            return;
        }

        if (!EnsureResources(dev)) {
            backBuf->Release();
            return;
        }

        if (lastPaintMs == 0 || (nowMs - lastPaintMs >= 160)) {
            if (!UpdateAndPaint(nowMs)) { backBuf->Release(); return; }
            lastPaintMs = nowMs;
        }

        // Flush right above LoadingDialogGMod.res (r10, b10, h=75) + 10px breathing gap
        float x0 = static_cast<float>(std::max<int>(10, static_cast<int>(bbDesc.Width) - 10 - kHudW)) - 0.5f;
        float y0 = static_cast<float>(std::max<int>(10, static_cast<int>(bbDesc.Height) - 85 - 10 - kHudH)) - 0.5f;
        float x1 = x0 + static_cast<float>(kHudW);
        float y1 = y0 + static_cast<float>(kHudH);

        D3DCOLOR col = D3DCOLOR_ARGB(fadeAlpha, 255, 255, 255);
        HudVertex verts[4] = {
            { x0, y0, 0.0f, 1.0f, col, 0.0f, 0.0f },
            { x1, y0, 0.0f, 1.0f, col, 1.0f, 0.0f },
            { x0, y1, 0.0f, 1.0f, col, 0.0f, 1.0f },
            { x1, y1, 0.0f, 1.0f, col, 1.0f, 1.0f },
        };

        IDirect3DSurface9* oldRT = nullptr;
        if (FAILED(dev->GetRenderTarget(0, &oldRT)) || !oldRT) { backBuf->Release(); return; }
        if (FAILED(stateBlock->Capture())) { oldRT->Release(); backBuf->Release(); return; }

        if (SUCCEEDED(dev->BeginScene())) {
            if (FAILED(dev->SetRenderTarget(0, backBuf))) {
                dev->EndScene();
                oldRT->Release();
                backBuf->Release();
                return;
            }
            D3DVIEWPORT9 vp{ 0, 0, bbDesc.Width, bbDesc.Height, 0.0f, 1.0f };
            dev->SetViewport(&vp);

            dev->SetVertexShader(nullptr);
            dev->SetPixelShader(nullptr);
            dev->SetFVF(kHudFvf);
            dev->SetTexture(0, tex);

            dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
            dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
            dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetRenderState(D3DRS_ZENABLE, FALSE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            dev->SetRenderState(D3DRS_LIGHTING, FALSE);
            dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
            dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

            dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(1, D3DTSS_COLOROP,   D3DTOP_DISABLE);
            dev->SetTextureStageState(1, D3DTSS_ALPHAOP,   D3DTOP_DISABLE);

            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);

            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(HudVertex));
            dev->EndScene();
        }

        if (oldRT) {
            dev->SetRenderTarget(0, oldRT);
            oldRT->Release();
        }
        stateBlock->Apply();
        backBuf->Release();
    }

    void Shutdown() {
        ReleaseD3D();
        canvas.ShutdownGdi();
    }
};

static LoadingHudRenderer g_renderer;

} // namespace

void LoadingHud_Poll() { throughput.update(); }

void LoadingHud_Render(void* pD3DDevice9) {
    g_renderer.Render(static_cast<IDirect3DDevice9*>(pD3DDevice9));
}

void LoadingHud_OnReset() {
    g_renderer.ReleaseD3D();
}

void LoadingHud_Shutdown() {
    g_renderer.Shutdown();
}
