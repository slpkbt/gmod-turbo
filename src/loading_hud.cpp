#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <d3d9.h>

#include "config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Global HUD Telemetry State (written lock-free by WorkshopTurbo)
// ---------------------------------------------------------------------------
WorkshopHudState g_hud;

namespace {

static constexpr int kHudW = 400; // Matches GMod LoadingDialogGMod.res width (400px)
static constexpr int kHudH = 128; // Compact modern glass telemetry card
static constexpr int kSparkSamples = 32;

struct HudVertex {
    float    x, y, z, rhw;
    D3DCOLOR color;
    float    u, v;
};
static constexpr DWORD kHudFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

// ---------------------------------------------------------------------------
// Color Helpers (0xAARRGGBB = BGRA little-endian in memory)
// ---------------------------------------------------------------------------
static inline uint32_t ARGB(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

static inline uint32_t BlendPixel(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return dst;
    uint32_t da = (dst >> 24) & 0xFF;
    uint32_t dr = (dst >> 16) & 0xFF;
    uint32_t dg = (dst >> 8)  & 0xFF;
    uint32_t db =  dst        & 0xFF;
    if (sa == 255) {
        return ARGB(255, sr, sg, sb);
    }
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
// Software RGBA Canvas + Antialiased GDI Glyph Mask Compositor
// ---------------------------------------------------------------------------
struct Canvas {
    uint32_t pixels[kHudW * kHudH];

    // Offscreen monochrome GDI scratch DIB for crisp antialiased Segoe UI text
    HDC      textDc   = nullptr;
    HBITMAP  textBmp  = nullptr;
    HBITMAP  oldBmp   = nullptr;
    uint32_t* textBits = nullptr;
    HFONT    fontTitle = nullptr;
    HFONT    fontBig   = nullptr;
    HFONT    fontMed   = nullptr;
    HFONT    fontSmall = nullptr;
    HFONT    fontTag   = nullptr;

    void InitGdi() {
        if (textDc) return;
        textDc = CreateCompatibleDC(nullptr);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kHudW;
        bmi.bmiHeader.biHeight      = -kHudH; // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        textBmp = CreateDIBSection(textDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&textBits), nullptr, 0);
        if (textBmp) {
            oldBmp = static_cast<HBITMAP>(SelectObject(textDc, textBmp));
        }
        SetBkMode(textDc, TRANSPARENT);
        SetTextColor(textDc, RGB(255, 255, 255));

        auto mkFont = [](int px, int weight, const wchar_t* face) -> HFONT {
            return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
        };
        fontTitle = mkFont(12, FW_BOLD,     L"Segoe UI");
        fontBig   = mkFont(16, FW_BOLD,     L"Segoe UI");
        fontMed   = mkFont(12, FW_SEMIBOLD, L"Segoe UI");
        fontSmall = mkFont(11, FW_NORMAL,   L"Segoe UI");
        fontTag   = mkFont(10, FW_BOLD,     L"Segoe UI");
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
            textDc = nullptr;
            textBmp = nullptr;
            oldBmp = nullptr;
            textBits = nullptr;
            fontTitle = fontBig = fontMed = fontSmall = fontTag = nullptr;
        }
    }

    void Clear() {
        std::memset(pixels, 0, sizeof(pixels));
    }

    inline void PutBlend(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || x >= kHudW || y < 0 || y >= kHudH) return;
        pixels[y * kHudW + x] = BlendPixel(pixels[y * kHudW + x], r, g, b, a);
    }

    void FillRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kHudW, x + w), y1 = std::min(kHudH, y + h);
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = pixels + py * kHudW;
            for (int px = x0; px < x1; ++px) {
                row[px] = BlendPixel(row[px], r, g, b, a);
            }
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
                float dx = (px + 0.5f) - cx;
                float dy = (py + 0.5f) - cy;
                float d  = std::sqrt(dx * dx + dy * dy);
                float cov = std::clamp(radius + 0.5f - d, 0.0f, 1.0f);
                if (cov > 0.0f) {
                    PutBlend(px, py, r, g, b, static_cast<uint8_t>(a * cov));
                }
            }
        }
    }

    // Apply subtle 4px rounded corner mask to outer card
    void ApplyRoundedCorners(int rad) {
        for (int py = 0; py < rad; ++py) {
            for (int px = 0; px < rad; ++px) {
                float dx = float(rad) - (px + 0.5f);
                float dy = float(rad) - (py + 0.5f);
                float d  = std::sqrt(dx * dx + dy * dy);
                float cov = std::clamp(float(rad) + 0.5f - d, 0.0f, 1.0f);
                auto scaleAlpha = [cov](uint32_t& p) {
                    uint8_t a = static_cast<uint8_t>(((p >> 24) & 0xFF) * cov);
                    p = (p & 0x00FFFFFFu) | (uint32_t(a) << 24);
                };
                scaleAlpha(pixels[py * kHudW + px]);
                scaleAlpha(pixels[py * kHudW + (kHudW - 1 - px)]);
                scaleAlpha(pixels[(kHudH - 1 - py) * kHudW + px]);
                scaleAlpha(pixels[(kHudH - 1 - py) * kHudW + (kHudW - 1 - px)]);
            }
        }
    }

    void DrawTextMask(HFONT font, const wchar_t* text, int x, int y, int w, int h,
                      UINT alignFlags, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        if (!textDc || !textBits || !text || !text[0]) return;
        int x0 = std::clamp(x, 0, kHudW);
        int y0 = std::clamp(y, 0, kHudH);
        int x1 = std::clamp(x + w, 0, kHudW);
        int y1 = std::clamp(y + h, 0, kHudH);
        if (x1 <= x0 || y1 <= y0) return;

        // Clear only target rect in scratch glyph mask DIB
        for (int py = y0; py < y1; ++py) {
            std::memset(textBits + py * kHudW + x0, 0, size_t(x1 - x0) * 4);
        }

        HFONT prev = static_cast<HFONT>(SelectObject(textDc, font));
        RECT rc = { x, y, x + w, y + h };
        DrawTextW(textDc, text, -1, &rc, DT_SINGLELINE | DT_NOPREFIX | alignFlags);
        SelectObject(textDc, prev);
        GdiFlush();

        // Porter-Duff composite antialiased coverage onto main canvas
        for (int py = y0; py < y1; ++py) {
            const uint32_t* srcRow = textBits + py * kHudW;
            uint32_t*       dstRow = pixels   + py * kHudW;
            for (int px = x0; px < x1; ++px) {
                uint32_t cov = srcRow[px] & 0xFFu;
                if (cov > 0) {
                    uint8_t effA = static_cast<uint8_t>((cov * a + 127) / 255);
                    dstRow[px] = BlendPixel(dstRow[px], r, g, b, effA);
                }
            }
        }
    }
};

// ---------------------------------------------------------------------------
// Real-Time Physical Network Throughput Sampler (zero VPN double-counting!)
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

        uint64_t hwBytes = 0, hwLink = 0;
        uint64_t fbBytes = 0, fbLink = 0;

        for (ULONG i = 0; i < tbl->NumEntries; ++i) {
            const MIB_IF_ROW2& row = tbl->Table[i];
            if (row.OperStatus != IfOperStatusUp) continue;
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;

            if (row.InterfaceAndOperStatusFlags.HardwareInterface) {
                hwBytes += row.InOctets;
                if (row.ReceiveLinkSpeed > hwLink && row.ReceiveLinkSpeed < 100000000000ULL) {
                    hwLink = row.ReceiveLinkSpeed;
                }
            } else if ((row.Type == IF_TYPE_ETHERNET_CSMACD || row.Type == IF_TYPE_IEEE80211) &&
                       row.TunnelType == TUNNEL_TYPE_NONE) {
                fbBytes += row.InOctets;
                if (row.ReceiveLinkSpeed > fbLink && row.ReceiveLinkSpeed < 100000000000ULL) {
                    fbLink = row.ReceiveLinkSpeed;
                }
            }
        }
        FreeMibTable(tbl);

        if (hwBytes > 0 || hwLink > 0) {
            outBytes   = hwBytes;
            outLinkBps = hwLink;
            return true;
        }
        outBytes   = fbBytes;
        outLinkBps = fbLink;
        return (fbBytes > 0 || fbLink > 0);
    }

    void Sample(uint64_t nowMs) {
        uint64_t curBytes = 0, curLink = 0;
        if (!ReadPhysicalInOctets(curBytes, curLink)) return;
        if (curLink > 0) linkBps = curLink;

        if (!initialized) {
            initialized = true;
            lastBytes   = curBytes;
            lastTickMs  = nowMs;
            return;
        }
        uint64_t dtMs = nowMs - lastTickMs;
        if (dtMs < 150) return;

        double dtSec = double(dtMs) / 1000.0;
        double instMBps = 0.0;
        if (curBytes >= lastBytes) {
            instMBps = double(curBytes - lastBytes) / (1048576.0 * dtSec);
        }
        lastBytes  = curBytes;
        lastTickMs = nowMs;

        // Smooth EMA so display feels crisp and steady
        smoothMBps = (instMBps < 0.01 && smoothMBps < 0.05)
            ? 0.0
            : (smoothMBps * 0.42 + instMBps * 0.58);

        double curMbps = smoothMBps * 8.0;
        if (curMbps > peakMbps) peakMbps = curMbps;

        spark[sparkHead] = static_cast<float>(smoothMBps);
        sparkHead = (sparkHead + 1) % kSparkSamples;
    }

    double GetScaleMbps() const {
        if (g_cfg.net_speed_mbps > 0) {
            return double(g_cfg.net_speed_mbps);
        }
        double nicMbps = (linkBps > 0) ? (double(linkBps) / 1000000.0) : 1000.0;
        double tier = 100.0;
        if (peakMbps > 520.0)      tier = 1000.0;
        else if (peakMbps > 260.0) tier = 500.0;
        else if (peakMbps > 105.0) tier = 250.0;
        else                       tier = 100.0;
        if (peakMbps > 1050.0)     tier = 2500.0;
        return std::min(tier, std::max(100.0, nicMbps));
    }
};

// ---------------------------------------------------------------------------
// HUD Controller + D3D9 Resources
// ---------------------------------------------------------------------------
struct LoadingHudRenderer {
    IDirect3DDevice9*     device      = nullptr;
    IDirect3DTexture9*    tex         = nullptr;
    IDirect3DStateBlock9* stateBlock  = nullptr;
    Canvas                canvas{};
    NetSampler            net{};

    uint64_t lastPaintMs      = 0;
    uint64_t lastExtBytes     = 0;
    uint64_t lastExtTickMs    = 0;
    double   smoothExtMBps    = 0.0;
    uint32_t lastLuaDone      = 0;
    uint64_t lastLuaTickMs    = 0;
    double   smoothLuaFps     = 0.0; // Lua files/sec
    uint64_t workerHoldUntil[16] = {}; // Visual 350ms LED hold per worker thread
    uint64_t luaHoldUntil[8]     = {}; // Visual 350ms LED hold per Lua cache writer thread

    void ReleaseD3D() {
        if (tex)        { tex->Release();        tex = nullptr; }
        if (stateBlock) { stateBlock->Release(); stateBlock = nullptr; }
        device = nullptr;
    }

    bool EnsureResources(IDirect3DDevice9* dev) {
        if (device != dev) {
            ReleaseD3D();
            device = dev;
        }
        canvas.InitGdi();
        if (!tex) {
            HRESULT hr = dev->CreateTexture(kHudW, kHudH, 1, D3DUSAGE_DYNAMIC,
                                            D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
            if (FAILED(hr) || !tex) return false;
            lastPaintMs = 0; // force initial paint
        }
        if (!stateBlock) {
            HRESULT hr = dev->CreateStateBlock(D3DSBT_ALL, &stateBlock);
            if (FAILED(hr) || !stateBlock) return false;
        }
        return true;
    }

    void UpdateAndPaint(uint64_t nowMs) {
        net.Sample(nowMs);

        // Compute real-time LZMA extraction throughput (MB/s)
        uint64_t curExtBytes = g_hud.extract_bytes_out.load(std::memory_order_relaxed);
        if (lastExtTickMs == 0) {
            lastExtTickMs = nowMs;
            lastExtBytes  = curExtBytes;
        } else {
            uint64_t dtMs = nowMs - lastExtTickMs;
            if (dtMs >= 150) {
                double instExt = 0.0;
                if (curExtBytes >= lastExtBytes) {
                    instExt = double(curExtBytes - lastExtBytes) / (1048576.0 * (double(dtMs) / 1000.0));
                }
                lastExtBytes  = curExtBytes;
                lastExtTickMs = nowMs;
                smoothExtMBps = (instExt < 0.05 && smoothExtMBps < 0.2)
                    ? 0.0
                    : (smoothExtMBps * 0.35 + instExt * 0.65);
            }
        }

        // Update visual LED hold timestamps for worker threads
        uint32_t rawMask = g_hud.extract_workers_mask.load(std::memory_order_relaxed);
        int totalWorkers = static_cast<int>(g_hud.extract_workers_total.load(std::memory_order_relaxed));
        if (totalWorkers <= 0) {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            int hw = static_cast<int>(si.dwNumberOfProcessors);
            totalWorkers = std::clamp(hw > 2 ? hw - 2 : 4, 4, 12);
        }
        totalWorkers = std::clamp(totalWorkers, 1, 16);

        uint32_t visMask = 0;
        int activeVisCount = 0;
        for (int i = 0; i < totalWorkers; ++i) {
            if (rawMask & (1u << i)) {
                workerHoldUntil[i] = nowMs + 350;
            }
            if (nowMs < workerHoldUntil[i]) {
                visMask |= (1u << i);
                ++activeVisCount;
            }
        }

        uint32_t qRem    = g_hud.queue_remaining.load(std::memory_order_relaxed);
        uint32_t qTotal  = g_hud.session_total.load(std::memory_order_relaxed);
        uint32_t dlAct   = g_hud.dl_active.load(std::memory_order_relaxed);
        uint32_t dlPend  = g_hud.dl_pending.load(std::memory_order_relaxed);
        uint32_t extQ    = g_hud.extract_queue_size.load(std::memory_order_relaxed);
        uint32_t extDone = g_hud.session_extracted.load(std::memory_order_relaxed);

        // Lua files download & async cache writer telemetry
        uint64_t luaTick    = g_hud.lua_last_tick.load(std::memory_order_relaxed);
        uint32_t luaDone    = g_hud.lua_done.load(std::memory_order_relaxed);
        uint32_t luaTotal   = g_hud.lua_total.load(std::memory_order_relaxed);
        uint32_t luaCacheQ  = g_hud.lua_cache_queue_size.load(std::memory_order_relaxed);
        uint32_t luaSaved   = g_hud.lua_cache_written.load(std::memory_order_relaxed);
        uint32_t luaMaskRaw = g_hud.lua_cache_workers_mask.load(std::memory_order_relaxed);
        int      luaWorkers = std::clamp(static_cast<int>(g_hud.lua_cache_workers_total.load(std::memory_order_relaxed)), 4, 8);

        if (lastLuaTickMs == 0) {
            lastLuaTickMs = nowMs;
            lastLuaDone   = luaDone;
        } else {
            uint64_t dtMs = nowMs - lastLuaTickMs;
            if (dtMs >= 150) {
                double instFps = (luaDone >= lastLuaDone)
                    ? double(luaDone - lastLuaDone) / (double(dtMs) / 1000.0)
                    : 0.0;
                lastLuaDone   = luaDone;
                lastLuaTickMs = nowMs;
                smoothLuaFps  = (instFps < 0.2 && smoothLuaFps < 0.5)
                    ? 0.0
                    : (smoothLuaFps * 0.4 + instFps * 0.6);
            }
        }

        uint32_t luaVisMask = 0;
        int luaActiveVis = 0;
        for (int i = 0; i < luaWorkers; ++i) {
            if (luaMaskRaw & (1u << i)) luaHoldUntil[i] = nowMs + 350;
            if (nowMs < luaHoldUntil[i]) { luaVisMask |= (1u << i); ++luaActiveVis; }
        }

        bool luaMode = (qRem == 0 && activeVisCount == 0 && extQ == 0) &&
                       ((luaTick > 0 && nowMs - luaTick < 2500) || luaActiveVis > 0 || luaCacheQ > 0);

        // -------------------------------------------------------------------
        // Paint Obsidian Glass Telemetry Card (400 x 128)
        // -------------------------------------------------------------------
        canvas.Clear();

        // Card base fill + border + 2px top neon accent gradient
        canvas.FillRect(0, 0, kHudW, kHudH, 12, 17, 28, 236);
        canvas.StrokeRect(0, 0, kHudW, kHudH, 56, 189, 248, 92);
        canvas.FillGradientH(1, 1, kHudW - 2, 2, 14, 165, 233, 192, 132, 252, 255);

        // Header row (y = 6..27)
        float pulse = 0.65f + 0.35f * std::sin(float(nowMs % 1600) * (6.283185f / 1600.0f));
        bool busy = (qRem > 0 || activeVisCount > 0 || extQ > 0 || luaMode);
        if (busy) {
            canvas.FillCircle(16.0f, 16.0f, 5.5f, 34, 197, 94, static_cast<uint8_t>(80 * pulse));
            canvas.FillCircle(16.0f, 16.0f, 3.2f, 74, 222, 128, 255);
        } else {
            canvas.FillCircle(16.0f, 16.0f, 3.2f, 56, 189, 248, 220);
        }

        canvas.DrawTextMask(canvas.fontTitle, L"GMODTURBO", 26, 9, 90, 16, DT_LEFT | DT_VCENTER, 248, 250, 252);
        canvas.DrawTextMask(canvas.fontMed,   L"v3.2",      110, 9, 32, 16, DT_LEFT | DT_VCENTER, 56, 189, 248);

        // Right header pill
        wchar_t pillBuf[64];
        if (luaMode && luaTotal > 0) {
            _snwprintf(pillBuf, 64, L"LUA  %u / %u", std::min(luaDone, luaTotal), luaTotal);
            canvas.FillRect(256, 7, 132, 18, 20, 36, 52, 235);
            canvas.StrokeRect(256, 7, 132, 18, 52, 211, 153, 120);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 256, 7, 132, 18, DT_CENTER | DT_VCENTER, 110, 231, 183);
        } else if (qTotal > 0 && qRem > 0) {
            uint32_t done = (qTotal >= qRem) ? (qTotal - qRem) : 0;
            _snwprintf(pillBuf, 64, L"WORKSHOP  %u / %u", done, qTotal);
            canvas.FillRect(258, 7, 130, 18, 22, 34, 54, 235);
            canvas.StrokeRect(258, 7, 130, 18, 56, 189, 248, 110);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 258, 7, 130, 18, DT_CENTER | DT_VCENTER, 125, 211, 252);
        } else if (activeVisCount > 0 || extQ > 0) {
            _snwprintf(pillBuf, 64, L"UNPACKING  +%u", extQ);
            canvas.FillRect(268, 7, 120, 18, 36, 22, 58, 235);
            canvas.StrokeRect(268, 7, 120, 18, 192, 132, 252, 125);
            canvas.DrawTextMask(canvas.fontTag, pillBuf, 268, 7, 120, 18, DT_CENTER | DT_VCENTER, 216, 180, 254);
        } else {
            canvas.FillRect(284, 7, 104, 18, 20, 30, 46, 225);
            canvas.StrokeRect(284, 7, 104, 18, 100, 116, 139, 95);
            canvas.DrawTextMask(canvas.fontTag, L"TURBO HUD", 284, 7, 104, 18, DT_CENTER | DT_VCENTER, 148, 163, 184);
        }

        // Divider 1
        canvas.FillRect(10, 29, kHudW - 20, 1, 148, 163, 184, 38);

        // -------------------------------------------------------------------
        // Section 1: NET (Download speed + ISP Load % + Live Sparkline)
        // -------------------------------------------------------------------
        double netMBps   = net.smoothMBps;
        double netMbps   = netMBps * 8.0;
        double scaleMbps = net.GetScaleMbps();
        double loadPct   = std::clamp((netMbps / std::max(1.0, scaleMbps)) * 100.0, 0.0, 100.0);

        canvas.DrawTextMask(canvas.fontTag, L"NET", 12, 36, 36, 14, DT_LEFT | DT_VCENTER, 56, 189, 248);

        wchar_t netMain[48], netSub[48], pctStr[24];
        _snwprintf(netMain, 48, L"%.1f MB/s", netMBps);
        _snwprintf(netSub,  48, L"%.0f Mbps", netMbps);
        _snwprintf(pctStr,  24, L"%d%%", static_cast<int>(loadPct + 0.5));

        canvas.DrawTextMask(canvas.fontBig,   netMain, 48, 33, 110, 19, DT_LEFT | DT_VCENTER, 248, 250, 252);
        canvas.DrawTextMask(canvas.fontSmall, netSub,  156, 36, 85, 15, DT_LEFT | DT_VCENTER, 148, 163, 184);

        // Dynamic % color (cyan -> emerald -> amber)
        uint8_t pr = 56, pg = 189, pb = 248;
        if (loadPct >= 88.0)      { pr = 250; pg = 204; pb = 21; }
        else if (loadPct >= 60.0) { pr = 74;  pg = 222; pb = 128; }
        canvas.DrawTextMask(canvas.fontBig, pctStr, 332, 33, 56, 19, DT_RIGHT | DT_VCENTER, pr, pg, pb);

        // Network load progress bar (x=12..266, y=54..61)
        constexpr int kBarX = 12, kBarY = 54, kBarW = 254, kBarH = 7;
        canvas.FillRect(kBarX, kBarY, kBarW, kBarH, 24, 35, 56, 245);
        int fillW = static_cast<int>(std::round(double(kBarW) * (loadPct / 100.0)));
        if (fillW > 0) {
            canvas.FillGradientH(kBarX, kBarY, fillW, kBarH, 2, 132, 199, 34, 211, 238, 255);
            canvas.FillRect(kBarX, kBarY, fillW, 1, 186, 230, 253, 140);
        }

        // Live scrolling Sparkline Area Chart (x=276..388, y=51..69)
        constexpr int kSpX = 276, kSpY = 51, kSpW = 112, kSpH = 19;
        canvas.FillRect(kSpX, kSpY, kSpW, kSpH, 16, 24, 39, 230);
        canvas.StrokeRect(kSpX, kSpY, kSpW, kSpH, 51, 65, 85, 110);

        float spMax = 0.0f;
        for (int i = 0; i < kSparkSamples; ++i) {
            if (net.spark[i] > spMax) spMax = net.spark[i];
        }
        spMax = std::max(spMax * 1.15f, 1.0f);

        for (int px = 1; px < kSpW - 1; ++px) {
            float pos = float(px - 1) / float(kSpW - 3) * float(kSparkSamples - 1);
            int idx0 = int(pos);
            int idx1 = std::min(idx0 + 1, kSparkSamples - 1);
            float frac = pos - float(idx0);
            float v0 = net.spark[(net.sparkHead + idx0) % kSparkSamples];
            float v1 = net.spark[(net.sparkHead + idx1) % kSparkSamples];
            float val = v0 + (v1 - v0) * frac;
            int barH = static_cast<int>(std::clamp(val / spMax, 0.0f, 1.0f) * float(kSpH - 3));
            if (barH > 0) {
                int topY = kSpY + kSpH - 1 - barH;
                canvas.FillRect(kSpX + px, topY, 1, barH, 56, 189, 248, 72);
                canvas.PutBlend(kSpX + px, topY, 125, 211, 252, 235);
            }
        }

        // NET sub-caption (y=63)
        wchar_t netMeta[96];
        wchar_t scaleTag[16];
        if (scaleMbps >= 1000.0) _snwprintf(scaleTag, 16, L"%.0fG", scaleMbps / 1000.0);
        else                     _snwprintf(scaleTag, 16, L"%.0fM", scaleMbps);
        if (luaMode) {
            _snwprintf(netMeta, 96, L"CNetChan 1MB/s  |  Frags: 24K  |  Scale: %ls", scaleTag);
        } else {
            _snwprintf(netMeta, 96, L"DL active: %u  |  FIFO: %u  |  Scale: %ls", dlAct, dlPend, scaleTag);
        }
        canvas.DrawTextMask(canvas.fontSmall, netMeta, 12, 63, 258, 13, DT_LEFT | DT_VCENTER, 148, 163, 184);

        // Divider 2
        canvas.FillRect(10, 79, kHudW - 20, 1, 148, 163, 184, 38);

        // -------------------------------------------------------------------
        // Section 2: UNPACK (Workshop LZMA) OR LUA I/O (Async cache/lua)
        // -------------------------------------------------------------------
        if (luaMode) {
            canvas.DrawTextMask(canvas.fontTag, L"LUA I/O", 12, 86, 52, 14, DT_LEFT | DT_VCENTER, 52, 211, 153);

            wchar_t luaSpd[48], thrLabel[32];
            if (smoothLuaFps >= 0.5) {
                _snwprintf(luaSpd, 48, L"%.0f files/s", smoothLuaFps);
                canvas.DrawTextMask(canvas.fontBig, luaSpd, 68, 83, 135, 19, DT_LEFT | DT_VCENTER, 248, 250, 252);
            } else {
                canvas.DrawTextMask(canvas.fontMed, L"ASYNC READY", 68, 85, 125, 16, DT_LEFT | DT_VCENTER, 110, 231, 183);
            }

            _snwprintf(thrLabel, 32, L"THREADS  %d / %d", luaActiveVis, luaWorkers);
            canvas.DrawTextMask(canvas.fontTag, thrLabel, 270, 85, 118, 15, DT_RIGHT | DT_VCENTER,
                                luaActiveVis > 0 ? 110 : 100, luaActiveVis > 0 ? 231 : 116, luaActiveVis > 0 ? 183 : 139);

            constexpr int kLedX = 12, kLedY = 106, kLedTotalW = 254, kLedH = 10, kGap = 4;
            int cellW = std::max(10, (kLedTotalW - kGap * (luaWorkers - 1)) / luaWorkers);
            for (int i = 0; i < luaWorkers; ++i) {
                int cx = kLedX + i * (cellW + kGap);
                bool active = (luaVisMask & (1u << i)) != 0;
                if (active) {
                    canvas.FillGradientH(cx, kLedY, cellW, kLedH, 16, 185, 129, 56, 189, 248, 255);
                    canvas.FillRect(cx, kLedY, cellW, 1, 209, 250, 229, 180);
                } else {
                    canvas.FillRect(cx, kLedY, cellW, kLedH, 24, 35, 56, 230);
                    canvas.FillRect(cx, kLedY, cellW, 1, 51, 65, 85, 140);
                }
            }

            wchar_t cacheStr[48];
            _snwprintf(cacheStr, 48, L"DISK: %u  Q: %u", luaSaved, luaCacheQ);
            canvas.DrawTextMask(canvas.fontMed, cacheStr, 272, 104, 116, 15, DT_RIGHT | DT_VCENTER, 226, 232, 240);
        } else {
            canvas.DrawTextMask(canvas.fontTag, L"UNPACK", 12, 86, 48, 14, DT_LEFT | DT_VCENTER, 192, 132, 252);

            wchar_t extMain[48], thrLabel[32];
            if (smoothExtMBps >= 0.1 || activeVisCount > 0) {
                _snwprintf(extMain, 48, L"%.1f MB/s", smoothExtMBps);
                canvas.DrawTextMask(canvas.fontBig, extMain, 64, 83, 125, 19, DT_LEFT | DT_VCENTER, 248, 250, 252);
            } else {
                canvas.DrawTextMask(canvas.fontMed, L"IDLE (ready)", 64, 85, 110, 16, DT_LEFT | DT_VCENTER, 100, 116, 139);
            }

            _snwprintf(thrLabel, 32, L"THREADS  %d / %d", activeVisCount, totalWorkers);
            if (activeVisCount > 0) {
                canvas.DrawTextMask(canvas.fontTag, thrLabel, 270, 85, 118, 15, DT_RIGHT | DT_VCENTER, 216, 180, 254);
            } else {
                canvas.DrawTextMask(canvas.fontTag, thrLabel, 270, 85, 118, 15, DT_RIGHT | DT_VCENTER, 100, 116, 139);
            }

            // Per-thread live activity LED blocks (x=12..266, y=106..116)
            constexpr int kLedX = 12, kLedY = 106, kLedTotalW = 254, kLedH = 10, kGap = 3;
            int cellW = std::max(6, (kLedTotalW - kGap * (totalWorkers - 1)) / totalWorkers);
            for (int i = 0; i < totalWorkers; ++i) {
                int cx = kLedX + i * (cellW + kGap);
                bool active = (visMask & (1u << i)) != 0;
                if (active) {
                    canvas.FillGradientH(cx, kLedY, cellW, kLedH, 168, 85, 247, 56, 189, 248, 255);
                    canvas.FillRect(cx, kLedY, cellW, 1, 243, 232, 255, 180);
                } else {
                    canvas.FillRect(cx, kLedY, cellW, kLedH, 24, 35, 56, 230);
                    canvas.FillRect(cx, kLedY, cellW, 1, 51, 65, 85, 140);
                }
            }

            // Right GMA counter & extract queue
            wchar_t gmaStr[48];
            _snwprintf(gmaStr, 48, L"GMA: %u   Q: %u", extDone, extQ);
            canvas.DrawTextMask(canvas.fontMed, gmaStr, 274, 104, 114, 15, DT_RIGHT | DT_VCENTER, 226, 232, 240);
        }

        canvas.ApplyRoundedCorners(5);

        // Upload RGBA canvas to D3D9 dynamic texture
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            auto* dst = static_cast<uint8_t*>(lr.pBits);
            for (int y = 0; y < kHudH; ++y) {
                std::memcpy(dst + y * lr.Pitch, canvas.pixels + y * kHudW, kHudW * 4);
            }
            tex->UnlockRect(0);
        }
    }

    void Render(IDirect3DDevice9* dev) {
        if (!dev || !g_cfg.show_loading_hud) return;

        uint64_t nowMs   = GetTickCount64();
        bool     pinned  = g_hud.pinned_visible.load(std::memory_order_relaxed);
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
            if (lastAct == 0) return;
            uint64_t idleMs = (nowMs >= lastAct) ? (nowMs - lastAct) : 0;
            if (idleMs >= 2600) return; // Zero GPU overhead during normal gameplay!
            if (idleMs > 1800) {
                fadeAlpha = static_cast<uint8_t>(255.0 * (1.0 - double(idleMs - 1800) / 800.0));
                if (fadeAlpha < 4) return;
            }
        }

        // Obtain backbuffer size (also validates device state)
        IDirect3DSurface9* backBuf = nullptr;
        if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) return;

        D3DSURFACE_DESC bbDesc{};
        bool descOk = SUCCEEDED(backBuf->GetDesc(&bbDesc));
        if (!descOk || bbDesc.Width < 420 || bbDesc.Height < 240) {
            backBuf->Release();
            return;
        }

        if (!EnsureResources(dev)) {
            backBuf->Release();
            return;
        }

        // Repaint HUD texture at ~5 Hz (every 200ms)
        if (lastPaintMs == 0 || (nowMs - lastPaintMs >= 200)) {
            lastPaintMs = nowMs;
            UpdateAndPaint(nowMs);
        }

        // Exact position: 400px wide, aligned flush above LoadingDialogGMod.res (r10, r10, 400x75) + 8px gap
        float x0 = static_cast<float>(std::max<int>(10, static_cast<int>(bbDesc.Width) - 10 - kHudW)) - 0.5f;
        float y0 = static_cast<float>(std::max<int>(10, static_cast<int>(bbDesc.Height) - 85 - 8 - kHudH)) - 0.5f;
        float x1 = x0 + static_cast<float>(kHudW);
        float y1 = y0 + static_cast<float>(kHudH);

        D3DCOLOR col = D3DCOLOR_ARGB(fadeAlpha, 255, 255, 255);
        HudVertex verts[4] = {
            { x0, y0, 0.0f, 1.0f, col, 0.0f, 0.0f },
            { x1, y0, 0.0f, 1.0f, col, 1.0f, 0.0f },
            { x0, y1, 0.0f, 1.0f, col, 0.0f, 1.0f },
            { x1, y1, 0.0f, 1.0f, col, 1.0f, 1.0f },
        };

        // Save full D3D9 state + current RT 0
        IDirect3DSurface9* oldRT = nullptr;
        dev->GetRenderTarget(0, &oldRT);
        stateBlock->Capture();

        if (SUCCEEDED(dev->BeginScene())) {
            dev->SetRenderTarget(0, backBuf);

            D3DVIEWPORT9 vp{};
            vp.X = 0; vp.Y = 0;
            vp.Width = bbDesc.Width; vp.Height = bbDesc.Height;
            vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
            dev->SetViewport(&vp);

            dev->SetVertexShader(nullptr);
            dev->SetPixelShader(nullptr);
            dev->SetFVF(kHudFvf);
            dev->SetTexture(0, tex);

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

        // Restore exact Source Engine RT & D3D9 state (Hook_SB_Apply also invalidates L1 cache!)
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

void LoadingHud_Render(void* pD3DDevice9) {
    g_renderer.Render(static_cast<IDirect3DDevice9*>(pD3DDevice9));
}

void LoadingHud_OnReset() {
    g_renderer.ReleaseD3D();
}

void LoadingHud_Shutdown() {
    g_renderer.Shutdown();
}
