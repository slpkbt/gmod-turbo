#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include "config.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// GModTurbo v3.2 Interactive Control Menu (Hotkey: F11)
//   - Live toggles apply immediately (0ms, no restart!) & auto-save to INI
//   - Boot-only patches clearly badged [RESTART], editable & saved to INI
//   - Dual input: Keyboard (UP/DOWN + ENTER/SPACE/LEFT/RIGHT + ESC/F11) AND Mouse Click
//   - Zero overhead when closed (single atomic check), 100% D3D9 StateBlock-safe
// ---------------------------------------------------------------------------

namespace {

static constexpr int kMenuW = 468;
static constexpr int kMenuH = 738;
static constexpr int kRowH  = 20;
static constexpr int kNumItems = 29;
static constexpr int kLiveCount = 23;

struct MenuVertex {
    float    x, y, z, rhw;
    D3DCOLOR color;
    float    u, v;
};
static constexpr DWORD kMenuFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

static inline uint32_t ARGB(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

static inline uint32_t BlendPx(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return dst;
    if (sa == 255) return ARGB(255, sr, sg, sb);
    uint32_t da = (dst >> 24) & 0xFF;
    uint32_t dr = (dst >> 16) & 0xFF;
    uint32_t dg = (dst >> 8)  & 0xFF;
    uint32_t db =  dst        & 0xFF;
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

static inline uint8_t Lerp8(uint8_t a, uint8_t b, float t) {
    float v = float(a) + (float(b) - float(a)) * std::clamp(t, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::clamp(int(v + 0.5f), 0, 255));
}

struct MenuCanvas {
    uint32_t  pixels[kMenuW * kMenuH];
    HDC       textDc    = nullptr;
    HBITMAP   textBmp   = nullptr;
    HBITMAP   oldBmp    = nullptr;
    uint32_t* textBits  = nullptr;
    HFONT     fTitle    = nullptr;
    HFONT     fSection  = nullptr;
    HFONT     fItem     = nullptr;
    HFONT     fBadge    = nullptr;
    HFONT     fSmall    = nullptr;

    void InitGdi() {
        if (textDc) return;
        textDc = CreateCompatibleDC(nullptr);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kMenuW;
        bmi.bmiHeader.biHeight      = -kMenuH;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        textBmp = CreateDIBSection(textDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&textBits), nullptr, 0);
        if (textBmp) oldBmp = static_cast<HBITMAP>(SelectObject(textDc, textBmp));
        SetBkMode(textDc, TRANSPARENT);
        SetTextColor(textDc, RGB(255, 255, 255));

        auto mk = [](int px, int w) -> HFONT {
            return CreateFontW(-px, 0, 0, 0, w, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        };
        fTitle   = mk(14, FW_BOLD);
        fSection = mk(10, FW_BOLD);
        fItem    = mk(13, FW_SEMIBOLD);
        fBadge   = mk(10, FW_BOLD);
        fSmall   = mk(11, FW_NORMAL);
    }

    void ShutdownGdi() {
        if (textDc) {
            if (oldBmp) SelectObject(textDc, oldBmp);
            if (textBmp) DeleteObject(textBmp);
            if (fTitle)   DeleteObject(fTitle);
            if (fSection) DeleteObject(fSection);
            if (fItem)    DeleteObject(fItem);
            if (fBadge)   DeleteObject(fBadge);
            if (fSmall)   DeleteObject(fSmall);
            DeleteDC(textDc);
            textDc = nullptr; textBmp = nullptr; oldBmp = nullptr; textBits = nullptr;
            fTitle = fSection = fItem = fBadge = fSmall = nullptr;
        }
    }

    void Clear() { std::memset(pixels, 0, sizeof(pixels)); }

    void FillRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kMenuW, x + w), y1 = std::min(kMenuH, y + h);
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = pixels + py * kMenuW;
            for (int px = x0; px < x1; ++px) row[px] = BlendPx(row[px], r, g, b, a);
        }
    }

    void FillGradH(int x, int y, int w, int h,
                   uint8_t r0, uint8_t g0, uint8_t b0,
                   uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a) {
        if (w <= 0 || h <= 0) return;
        int x0 = std::max(0, x), y0 = std::max(0, y);
        int x1 = std::min(kMenuW, x + w), y1 = std::min(kMenuH, y + h);
        float denom = (w > 1) ? float(w - 1) : 1.0f;
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = pixels + py * kMenuW;
            for (int px = x0; px < x1; ++px) {
                float t = float(px - x) / denom;
                row[px] = BlendPx(row[px], Lerp8(r0, r1, t), Lerp8(g0, g1, t), Lerp8(b0, b1, t), a);
            }
        }
    }

    void StrokeRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        FillRect(x, y, w, 1, r, g, b, a);
        FillRect(x, y + h - 1, w, 1, r, g, b, a);
        FillRect(x, y + 1, 1, std::max(0, h - 2), r, g, b, a);
        FillRect(x + w - 1, y + 1, 1, std::max(0, h - 2), r, g, b, a);
    }

    void FillCircle(float cx, float cy, float rad, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, int(std::floor(cx - rad - 1.0f)));
        int x1 = std::min(kMenuW - 1, int(std::ceil(cx + rad + 1.0f)));
        int y0 = std::max(0, int(std::floor(cy - rad - 1.0f)));
        int y1 = std::min(kMenuH - 1, int(std::ceil(cy + rad + 1.0f)));
        for (int py = y0; py <= y1; ++py) {
            for (int px = x0; px <= x1; ++px) {
                float dx = (px + 0.5f) - cx, dy = (py + 0.5f) - cy;
                float cov = std::clamp(rad + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
                if (cov > 0.0f) {
                    pixels[py * kMenuW + px] = BlendPx(pixels[py * kMenuW + px], r, g, b, static_cast<uint8_t>(a * cov));
                }
            }
        }
    }

    void RoundCorners(int rad) {
        for (int py = 0; py < rad; ++py) {
            for (int px = 0; px < rad; ++px) {
                float dx = float(rad) - (px + 0.5f), dy = float(rad) - (py + 0.5f);
                float cov = std::clamp(float(rad) + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
                auto sc = [cov](uint32_t& p) {
                    uint8_t a = static_cast<uint8_t>(((p >> 24) & 0xFF) * cov);
                    p = (p & 0x00FFFFFFu) | (uint32_t(a) << 24);
                };
                sc(pixels[py * kMenuW + px]);
                sc(pixels[py * kMenuW + (kMenuW - 1 - px)]);
                sc(pixels[(kMenuH - 1 - py) * kMenuW + px]);
                sc(pixels[(kMenuH - 1 - py) * kMenuW + (kMenuW - 1 - px)]);
            }
        }
    }

    void DrawTextMask(HFONT font, const wchar_t* text, int x, int y, int w, int h,
                      UINT flags, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        if (!textDc || !textBits || !text || !text[0]) return;
        int x0 = std::clamp(x, 0, kMenuW), y0 = std::clamp(y, 0, kMenuH);
        int x1 = std::clamp(x + w, 0, kMenuW), y1 = std::clamp(y + h, 0, kMenuH);
        if (x1 <= x0 || y1 <= y0) return;

        for (int py = y0; py < y1; ++py) {
            std::memset(textBits + py * kMenuW + x0, 0, size_t(x1 - x0) * 4);
        }
        HFONT prev = static_cast<HFONT>(SelectObject(textDc, font));
        RECT rc = { x, y, x + w, y + h };
        DrawTextW(textDc, text, -1, &rc, DT_SINGLELINE | DT_NOPREFIX | flags);
        SelectObject(textDc, prev);
        GdiFlush();

        for (int py = y0; py < y1; ++py) {
            const uint32_t* sr = textBits + py * kMenuW;
            uint32_t*       dr = pixels   + py * kMenuW;
            for (int px = x0; px < x1; ++px) {
                uint32_t cov = sr[px] & 0xFFu;
                if (cov > 0) {
                    dr[px] = BlendPx(dr[px], r, g, b, static_cast<uint8_t>((cov * a + 127) / 255));
                }
            }
        }
    }

    void DrawToggleSwitch(int x, int y, bool on) {
        constexpr int swW = 36, swH = 16;
        if (on) {
            FillGradH(x, y, swW, swH, 14, 165, 233, 52, 211, 153, 255);
            FillCircle(float(x + swW - 8), float(y + swH / 2), 5.5f, 248, 250, 252, 255);
        } else {
            FillRect(x, y, swW, swH, 30, 41, 59, 255);
            StrokeRect(x, y, swW, swH, 71, 85, 105, 190);
            FillCircle(float(x + 8), float(y + swH / 2), 5.2f, 148, 163, 184, 240);
        }
    }
};

struct MenuItemDef {
    const wchar_t* label;
    bool           requiresRestart;
};

static constexpr MenuItemDef kItems[kNumItems] = {
    // 0..18: Live runtime toggles (instant, zero restart!)
    { L"Visual Preset",                  false },
    { L"D3D9 State & Shader Const Cache",false },
    { L"D3D9 Resource Binding Cache",    false },
    { L"Adaptive SetupBones Cache",      false },
    { L"Smart Half-Rate RTT Shadows",    false },
    { L"BSP Hi-Z Occlusion Culler",      false },
    { L"StaticProp Hi-Z & Small Culler", false },
    { L"Particle Frustum+HiZ Culler",    false },
    { L"Anim/Interp/Think Throttle",     false },
    { L"VGUI Surface & Zero-Alpha Skip", false },
    { L"VFileSystem022 Neg-Lookup Cache",false },
    { L"Lua ents/LocalPlayer Cache",     false },
    { L"SQLite WAL & SpawnIcon Anti-Stutter", false },
    { L"Console Spam & Font Deduplicator", false },
    { L"Frame-Budgeted LuaJIT GC",       false },
    { L"Workshop Parallel Turbo",        false },
    { L"Async Lua Cache Disk Writer",    false },
    { L"Server Browser Turbo (UDP/JS)",  false },
    { L"FastJoin Mode (Speedrun)",       false },
    { L"FastJoin: Skip Remote LoadingURL",false },
    { L"FastDisconnect (Instant Leave)", false },
    { L"Loading Telemetry HUD",          false },
    { L"60Hz HUD RT Compositor",         false },
    // 23..28: Boot-only patches (saved to INI, applied on restart)
    { L"DXVK 3.2 Vulkan Backend",        true  },
    { L"Borderless Fullscreen (No Flicker)", true },
    { L"Tier0 512MB Slab (<=8KB)",       true  },
    { L"ThreadPool Multicore Unlock",    true  },
    { L"FastBoot NVMe Page Prewarm",     true  },
    { L"FastBoot: Skip Startup Addons",  true  },
};

static std::atomic<bool> g_menuOpen{false};

struct TurboMenuRenderer {
    IDirect3DDevice9*     device     = nullptr;
    IDirect3DTexture9*    tex        = nullptr;
    IDirect3DStateBlock9* stateBlock = nullptr;
    MenuCanvas            canvas{};

    int      selectedIdx     = 0;
    bool     restartPending  = false;
    bool     dirty           = true;
    uint64_t lastPaintMs     = 0;
    uint64_t lastSavedMs     = 0;

    // Input edge states
    bool prevUp    = false;
    bool prevDown  = false;
    bool prevEnter = false;
    bool prevLeft  = false;
    bool prevRight = false;
    bool prevEsc   = false;
    bool prevLmb   = false;

    // Exact Y coordinate of each item row inside the 468x738 card
    int RowY(int idx) const {
        if (idx < kLiveCount) {
            return 58 + idx * kRowH;                    // Live section: 58..517
        }
        return 542 + (idx - kLiveCount) * kRowH;        // Boot-only section: 542..661
    }

    bool GetItemBool(int idx) const {
        switch (idx) {
            case 1:  return g_cfg.enable_state_cache;
            case 2:  return g_cfg.enable_resource_cache;
            case 3:  return g_cfg.enable_bone_cache;
            case 4:  return g_cfg.enable_smart_shadows;
            case 5:  return g_cfg.enable_hiz_occlusion;
            case 6:  return g_cfg.enable_staticprop_cull;
            case 7:  return g_cfg.enable_particle_cull;
            case 8:  return g_cfg.enable_interp_throttle;
            case 9:  return g_cfg.enable_surface_turbo;
            case 10: return g_cfg.enable_filesystem_cache;
            case 11: return g_cfg.enable_lua_ent_cache;
            case 12: return g_cfg.enable_sqlite_wal && g_cfg.enable_spawnicon_throttle;
            case 13: return g_cfg.enable_console_dedup && g_cfg.enable_font_dedup;
            case 14: return g_cfg.enable_frame_budget_gc;
            case 15: return g_cfg.enable_workshop_turbo;
            case 16: return g_cfg.enable_async_lua_cache;
            case 17: return g_cfg.enable_server_browser_turbo;
            case 18: return g_cfg.enable_fast_join;
            case 19: return g_cfg.skip_remote_loadingurl;
            case 20: return g_cfg.enable_fast_disconnect;
            case 21: return g_cfg.show_loading_hud;
            case 22: return g_cfg.enable_hud_rt_cache;
            case 23: return g_cfg.use_dxvk;
            case 24: return g_cfg.enable_borderless_fullscreen;
            case 25: return g_cfg.enable_slab_allocator;
            case 26: return g_cfg.enable_threadpool_unlock;
            case 27: return g_cfg.enable_fast_boot;
            case 28: return g_cfg.enable_skip_startup_workshop;
            default: return true;
        }
    }

    void ToggleItem(int idx, int dir = 1) {
        switch (idx) {
            case 0: {
                int p = (static_cast<int>(g_cfg.preset) + (dir >= 0 ? 1 : 3)) % 4;
                g_cfg.preset = static_cast<TurboPreset>(p);
                EnginePatch_RequestApplyCVars();
                break;
            }
            case 1:
                g_cfg.enable_state_cache = !g_cfg.enable_state_cache;
                g_cfg.enable_shader_const_cache = g_cfg.enable_state_cache;
                break;
            case 2:  g_cfg.enable_resource_cache       = !g_cfg.enable_resource_cache; break;
            case 3:  g_cfg.enable_bone_cache           = !g_cfg.enable_bone_cache; break;
            case 4:  g_cfg.enable_smart_shadows        = !g_cfg.enable_smart_shadows; break;
            case 5:  g_cfg.enable_hiz_occlusion        = !g_cfg.enable_hiz_occlusion; break;
            case 6:  g_cfg.enable_staticprop_cull      = !g_cfg.enable_staticprop_cull; break;
            case 7:  g_cfg.enable_particle_cull        = !g_cfg.enable_particle_cull; break;
            case 8:  g_cfg.enable_interp_throttle      = !g_cfg.enable_interp_throttle; break;
            case 9:  g_cfg.enable_surface_turbo        = !g_cfg.enable_surface_turbo; break;
            case 10: g_cfg.enable_filesystem_cache     = !g_cfg.enable_filesystem_cache; break;
            case 11: g_cfg.enable_lua_ent_cache        = !g_cfg.enable_lua_ent_cache; break;
            case 12: {
                bool next = !(g_cfg.enable_sqlite_wal && g_cfg.enable_spawnicon_throttle);
                g_cfg.enable_sqlite_wal = next;
                g_cfg.enable_spawnicon_throttle = next;
                g_cfg.enable_postspawn_prewarm = next;
                break;
            }
            case 13: {
                bool next = !(g_cfg.enable_console_dedup && g_cfg.enable_font_dedup);
                g_cfg.enable_console_dedup = next;
                g_cfg.enable_font_dedup = next;
                break;
            }
            case 14: g_cfg.enable_frame_budget_gc      = !g_cfg.enable_frame_budget_gc; break;
            case 15: g_cfg.enable_workshop_turbo       = !g_cfg.enable_workshop_turbo; break;
            case 16: g_cfg.enable_async_lua_cache      = !g_cfg.enable_async_lua_cache; break;
            case 17: g_cfg.enable_server_browser_turbo = !g_cfg.enable_server_browser_turbo; break;
            case 18:
                g_cfg.fastjoin_mode = (g_cfg.fastjoin_mode == 0) ? 1 : 0;
                g_cfg.enable_fast_join = true;
                EnginePatch_RequestApplyCVars();
                break;
            case 19: g_cfg.skip_remote_loadingurl      = !g_cfg.skip_remote_loadingurl; EnginePatch_RequestApplyCVars(); break;
            case 20: g_cfg.enable_fast_disconnect      = !g_cfg.enable_fast_disconnect; EnginePatch_RequestApplyCVars(); break;
            case 21: g_cfg.show_loading_hud            = !g_cfg.show_loading_hud; break;
            case 22: g_cfg.enable_hud_rt_cache         = !g_cfg.enable_hud_rt_cache; break;
            case 23: g_cfg.use_dxvk                    = !g_cfg.use_dxvk; restartPending = true; break;
            case 24: g_cfg.enable_borderless_fullscreen= !g_cfg.enable_borderless_fullscreen; restartPending = true; break;
            case 25: g_cfg.enable_slab_allocator       = !g_cfg.enable_slab_allocator; restartPending = true; break;
            case 26: g_cfg.enable_threadpool_unlock    = !g_cfg.enable_threadpool_unlock; restartPending = true; break;
            case 27: g_cfg.enable_fast_boot            = !g_cfg.enable_fast_boot; restartPending = true; break;
            case 28: g_cfg.enable_skip_startup_workshop= !g_cfg.enable_skip_startup_workshop; restartPending = true; break;
            default: return;
        }
        TurboSaveConfig();
        lastSavedMs = GetTickCount64();
        dirty = true;
    }

    void PollInput(HWND hWnd, int menuX, int menuY) {
        DWORD fgPid = 0;
        HWND fg = GetForegroundWindow();
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid != GetCurrentProcessId()) return;

        auto keyDown = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        bool up    = keyDown(VK_UP);
        bool down  = keyDown(VK_DOWN);
        bool enter = keyDown(VK_RETURN) || keyDown(VK_SPACE);
        bool left  = keyDown(VK_LEFT);
        bool right = keyDown(VK_RIGHT);
        bool esc   = keyDown(VK_ESCAPE);
        bool lmb   = keyDown(VK_LBUTTON);

        if (up && !prevUp) {
            selectedIdx = (selectedIdx + kNumItems - 1) % kNumItems;
            dirty = true;
        }
        if (down && !prevDown) {
            selectedIdx = (selectedIdx + 1) % kNumItems;
            dirty = true;
        }
        if ((enter && !prevEnter) || (right && !prevRight)) {
            ToggleItem(selectedIdx, +1);
        }
        if (left && !prevLeft) {
            ToggleItem(selectedIdx, -1);
        }
        if (esc && !prevEsc) {
            g_menuOpen.store(false, std::memory_order_relaxed);
        }

        // Mouse hover & click support when cursor is visible (Menu / ESC / Tab / Spawnmenu)
        CURSORINFO ci{ sizeof(CURSORINFO) };
        if (hWnd && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(hWnd, &pt)) {
                int lx = pt.x - menuX;
                int ly = pt.y - menuY;
                if (lx >= 10 && lx <= kMenuW - 10) {
                    for (int i = 0; i < kNumItems; ++i) {
                        int ry = RowY(i);
                        if (ly >= ry && ly < ry + kRowH) {
                            if (selectedIdx != i) {
                                selectedIdx = i;
                                dirty = true;
                            }
                            if (lmb && !prevLmb) {
                                ToggleItem(i, +1);
                            }
                            break;
                        }
                    }
                }
            }
        }

        prevUp = up; prevDown = down; prevEnter = enter;
        prevLeft = left; prevRight = right; prevEsc = esc; prevLmb = lmb;
    }

    void FormatShortCount(wchar_t* buf, size_t cap, uint64_t v) const {
        if (v >= 1000000ULL)      _snwprintf(buf, cap, L"%.1fM", double(v) / 1000000.0);
        else if (v >= 1000ULL)    _snwprintf(buf, cap, L"%.1fk", double(v) / 1000.0);
        else                      _snwprintf(buf, cap, L"%llu", (unsigned long long)v);
    }

    void Paint(uint64_t nowMs) {
        canvas.Clear();

        // Obsidian glass card
        canvas.FillRect(0, 0, kMenuW, kMenuH, 11, 16, 27, 240);
        canvas.StrokeRect(0, 0, kMenuW, kMenuH, 56, 189, 248, 96);
        canvas.FillGradH(1, 1, kMenuW - 2, 3, 14, 165, 233, 192, 132, 252, 255);

        // Header (y = 8..40)
        canvas.FillCircle(20.0f, 23.0f, 4.0f, 74, 222, 128, 255);
        canvas.DrawTextMask(canvas.fTitle, L"GMODTURBO", 32, 14, 105, 18, DT_LEFT | DT_VCENTER, 248, 250, 252);
        canvas.DrawTextMask(canvas.fItem,  L"v6.3 CONTROL", 132, 15, 115, 17, DT_LEFT | DT_VCENTER, 56, 189, 248);

        wchar_t fpsBuf[64];
        double fps  = g_stats.last_avg_fps.load(std::memory_order_relaxed);
        double low1 = g_stats.last_low1_fps.load(std::memory_order_relaxed);
        _snwprintf(fpsBuf, 64, L"%.0f FPS  |  1%% Low %.0f", fps, low1);
        canvas.FillRect(298, 12, 156, 22, 20, 32, 50, 240);
        canvas.StrokeRect(298, 12, 156, 22, 56, 189, 248, 100);
        canvas.DrawTextMask(canvas.fBadge, fpsBuf, 298, 12, 156, 22, DT_CENTER | DT_VCENTER, 125, 211, 252);

        canvas.FillRect(12, 41, kMenuW - 24, 1, 148, 163, 184, 42);

        // Section 1 header
        canvas.DrawTextMask(canvas.fSection, L"LIVE PATCHES  (INSTANT — NO RESTART)", 16, 44, 300, 14,
                            DT_LEFT | DT_VCENTER, 56, 189, 248);

        // Render all items
        for (int i = 0; i < kNumItems; ++i) {
            if (i == kLiveCount) {
                canvas.FillRect(12, 522, kMenuW - 24, 1, 148, 163, 184, 42);
                canvas.DrawTextMask(canvas.fSection, L"BOOT-ONLY PATCHES  (APPLIED ON RESTART)", 16, 526, 340, 14,
                                    DT_LEFT | DT_VCENTER, 251, 191, 36);
            }

            int ry = RowY(i);
            bool sel = (i == selectedIdx);
            if (sel) {
                canvas.FillRect(10, ry, kMenuW - 20, kRowH - 2, 26, 42, 68, 235);
                canvas.FillRect(10, ry, 3, kRowH - 2, 56, 189, 248, 255);
            } else if ((i & 1) == 1) {
                canvas.FillRect(10, ry, kMenuW - 20, kRowH - 2, 16, 23, 38, 130);
            }

            canvas.DrawTextMask(canvas.fItem, kItems[i].label, 22, ry, 250, kRowH - 2,
                                DT_LEFT | DT_VCENTER,
                                sel ? 248 : 226, sel ? 250 : 232, sel ? 252 : 240);

            // Live micro-counter pill in the middle-right for key modules
            wchar_t meta[40] = {};
            if (i == 2) {
                uint64_t rt = g_stats.res_calls_total.load(std::memory_order_relaxed);
                uint64_t rf = g_stats.res_calls_filtered.load(std::memory_order_relaxed);
                if (rt > 0) _snwprintf(meta, 40, L"%.0f%% saved", 100.0 * double(rf) / double(rt));
            } else if (i == 3) {
                uint64_t b = g_stats.bones_cached_hits.load(std::memory_order_relaxed);
                if (b > 0) { wchar_t n[16]; FormatShortCount(n, 16, b); _snwprintf(meta, 40, L"%ls hits", n); }
            } else if (i == 4) {
                uint64_t s = g_stats.shadows_throttled.load(std::memory_order_relaxed);
                if (s > 0) { wchar_t n[16]; FormatShortCount(n, 16, s); _snwprintf(meta, 40, L"%ls skipped", n); }
            } else if (i == 5) {
                uint64_t c = g_stats.hiz_culled_models.load(std::memory_order_relaxed);
                if (c > 0) { wchar_t n[16]; FormatShortCount(n, 16, c); _snwprintf(meta, 40, L"%ls culled", n); }
            } else if (i == 6) {
                uint64_t sp = g_stats.staticprops_culled.load(std::memory_order_relaxed)
                            + g_stats.small_models_culled.load(std::memory_order_relaxed);
                if (sp > 0) { wchar_t n[16]; FormatShortCount(n, 16, sp); _snwprintf(meta, 40, L"%ls culled", n); }
            } else if (i == 7) {
                uint64_t pt = g_stats.particles_culled.load(std::memory_order_relaxed);
                if (pt > 0) { wchar_t n[16]; FormatShortCount(n, 16, pt); _snwprintf(meta, 40, L"%ls culled", n); }
            } else if (i == 8) {
                uint64_t it = g_stats.interp_throttled.load(std::memory_order_relaxed)
                            + g_stats.anim_throttled.load(std::memory_order_relaxed)
                            + g_stats.think_throttled.load(std::memory_order_relaxed);
                if (it > 0) { wchar_t n[16]; FormatShortCount(n, 16, it); _snwprintf(meta, 40, L"%ls saved", n); }
            } else if (i == 9) {
                uint64_t vg = g_stats.surface_text_hits.load(std::memory_order_relaxed)
                            + g_stats.surface_rgba_skipped.load(std::memory_order_relaxed)
                            + g_stats.surface_draw_skipped.load(std::memory_order_relaxed);
                if (vg > 0) { wchar_t n[16]; FormatShortCount(n, 16, vg); _snwprintf(meta, 40, L"%ls saved", n); }
            } else if (i == 10) {
                uint64_t fs = g_stats.fs_neg_cache_hits.load(std::memory_order_relaxed);
                if (fs > 0) { wchar_t n[16]; FormatShortCount(n, 16, fs); _snwprintf(meta, 40, L"%ls hits", n); }
            } else if (i == 12) {
                uint64_t mb = g_stats.postspawn_prewarmed_mb.load(std::memory_order_relaxed);
                if (mb > 0) _snwprintf(meta, 40, L"%lluMB warm", (unsigned long long)mb);
            } else if (i == 13) {
                uint64_t cf = g_stats.console_spam_filtered.load(std::memory_order_relaxed)
                            + g_stats.fonts_deduped.load(std::memory_order_relaxed);
                if (cf > 0) { wchar_t n[16]; FormatShortCount(n, 16, cf); _snwprintf(meta, 40, L"%ls saved", n); }
            } else if (i == 17) {
                uint64_t f = g_stats.servers_fast_loaded.load(std::memory_order_relaxed);
                uint64_t c = g_stats.servers_cached_count.load(std::memory_order_relaxed);
                uint32_t w = g_stats.server_browser_workers.load(std::memory_order_relaxed);
                if (f > 0 && w > 0) { wchar_t n[16]; FormatShortCount(n, 16, f); _snwprintf(meta, 40, L"%ls (%uT)", n, w); }
                else if (f > 0)     { wchar_t n[16]; FormatShortCount(n, 16, f); _snwprintf(meta, 40, L"%ls fast", n); }
                else if (c > 0)     { wchar_t n[16]; FormatShortCount(n, 16, c); _snwprintf(meta, 40, L"%ls cached", n); }
            } else if (i == 18) {
                double js = g_stats.fastjoin_last_sec.load(std::memory_order_relaxed);
                if (js > 0.1) _snwprintf(meta, 40, L"last %.1fs", js);
            } else if (i == 20) {
                double dm = g_stats.fastdisconnect_last_ms.load(std::memory_order_relaxed);
                if (dm > 0.5) _snwprintf(meta, 40, L"last %.0fms", dm);
            } else if (i == 25) {
                uint64_t a = g_stats.slab_alloc_hits.load(std::memory_order_relaxed);
                if (a > 0) { wchar_t n[16]; FormatShortCount(n, 16, a); _snwprintf(meta, 40, L"%ls allocs", n); }
            } else if (i == 28) {
                uint32_t sk = g_stats.fastboot_addons_skipped.load(std::memory_order_relaxed);
                if (sk > 0) _snwprintf(meta, 40, L"%u skipped", sk);
            }

            if (meta[0]) {
                int mx = (kItems[i].requiresRestart || i == 18) ? 250 : 272;
                int mw = (kItems[i].requiresRestart || i == 18) ? 116 : 132;
                if (kItems[i].requiresRestart) mw = 86;
                canvas.DrawTextMask(canvas.fSmall, meta, mx, ry, mw, kRowH - 2,
                                    DT_RIGHT | DT_VCENTER, 148, 163, 184);
            }

            if (i == 0) {
                // Preset selector pill
                const wchar_t* pname = L"QUALITY";
                uint8_t pr = 74, pg = 222, pb = 128;
                if (g_cfg.preset == TurboPreset::Balanced)     { pname = L"BALANCED"; pr = 56;  pg = 189; pb = 248; }
                else if (g_cfg.preset == TurboPreset::MaxFPS)  { pname = L"MAX FPS";  pr = 250; pg = 204; pb = 21;  }
                else if (g_cfg.preset == TurboPreset::Extreme) { pname = L"EXTREME";  pr = 244; pg = 114; pb = 182; }
                canvas.FillRect(374, ry + 1, 76, 17, 20, 32, 50, 240);
                canvas.StrokeRect(374, ry + 1, 76, 17, pr, pg, pb, 160);
                canvas.DrawTextMask(canvas.fBadge, pname, 374, ry + 1, 76, 17, DT_CENTER | DT_VCENTER, pr, pg, pb);
            } else if (i == 18) {
                // FastJoin speed mode selector pill (NORMAL / HYPER — 0 ERRORs!)
                const wchar_t* mname = (g_cfg.fastjoin_mode >= 1) ? L"HYPER" : L"NORMAL";
                uint8_t mr = (g_cfg.fastjoin_mode >= 1) ? 56  : 74;
                uint8_t mg = (g_cfg.fastjoin_mode >= 1) ? 189 : 222;
                uint8_t mb = (g_cfg.fastjoin_mode >= 1) ? 248 : 128;
                canvas.FillRect(374, ry + 1, 76, 17, 20, 32, 50, 240);
                canvas.StrokeRect(374, ry + 1, 76, 17, mr, mg, mb, 180);
                canvas.DrawTextMask(canvas.fBadge, mname, 374, ry + 1, 76, 17, DT_CENTER | DT_VCENTER, mr, mg, mb);
            } else {
                if (kItems[i].requiresRestart) {
                    canvas.FillRect(344, ry + 2, 58, 15, 50, 34, 14, 230);
                    canvas.StrokeRect(344, ry + 2, 58, 15, 245, 158, 11, 140);
                    canvas.DrawTextMask(canvas.fBadge, L"RESTART", 344, ry + 2, 58, 15,
                                        DT_CENTER | DT_VCENTER, 251, 191, 36);
                }
                canvas.DrawToggleSwitch(414, ry + 1, GetItemBool(i));
            }
        }

        // Footer telemetry + status bar (y = 681..734)
        canvas.FillRect(12, 681, kMenuW - 24, 1, 148, 163, 184, 42);

        wchar_t bCnt[16], spCnt[16], fsCnt[16], vgCnt[16], tele[128];
        FormatShortCount(bCnt, 16, g_stats.bones_cached_hits.load(std::memory_order_relaxed));
        FormatShortCount(spCnt, 16, g_stats.staticprops_culled.load(std::memory_order_relaxed)
                                  + g_stats.hiz_culled_models.load(std::memory_order_relaxed)
                                  + g_stats.particles_culled.load(std::memory_order_relaxed));
        FormatShortCount(fsCnt, 16, g_stats.fs_neg_cache_hits.load(std::memory_order_relaxed));
        FormatShortCount(vgCnt, 16, g_stats.surface_text_hits.load(std::memory_order_relaxed));
        _snwprintf(tele, 128, L"Draws/f: %.0f | Bones: %ls | Cull: %ls | FS: %ls | VGUI: %ls | P:%u",
                   g_stats.last_avg_draws.load(std::memory_order_relaxed),
                   bCnt, spCnt, fsCnt, vgCnt,
                   g_stats.threadpool_threads.load(std::memory_order_relaxed));
        canvas.DrawTextMask(canvas.fSmall, tele, 16, 687, kMenuW - 32, 16, DT_LEFT | DT_VCENTER, 148, 163, 184);

        if (restartPending) {
            canvas.FillRect(14, 707, kMenuW - 28, 22, 55, 36, 12, 235);
            canvas.StrokeRect(14, 707, kMenuW - 28, 22, 245, 158, 11, 160);
            canvas.DrawTextMask(canvas.fBadge, L"BOOT PATCH CHANGED — RESTART GARRY'S MOD TO APPLY",
                                14, 707, kMenuW - 28, 22, DT_CENTER | DT_VCENTER, 253, 224, 71);
        } else if (lastSavedMs > 0 && nowMs - lastSavedMs < 2200) {
            canvas.FillRect(14, 707, kMenuW - 28, 22, 14, 46, 36, 235);
            canvas.StrokeRect(14, 707, kMenuW - 28, 22, 52, 211, 153, 150);
            canvas.DrawTextMask(canvas.fBadge, L"SAVED TO gmod_turbo.ini  (LIVE APPLIED)",
                                14, 707, kMenuW - 28, 22, DT_CENTER | DT_VCENTER, 110, 231, 183);
        } else {
            canvas.DrawTextMask(canvas.fSmall,
                                L"ENTER/CLICK Toggle  |  Alt+F11: 10s C++ & Lua Profiler  |  F11/ESC",
                                16, 709, kMenuW - 32, 18, DT_CENTER | DT_VCENTER, 100, 116, 139);
        }

        canvas.RoundCorners(6);

        if (tex) {
            D3DLOCKED_RECT lr{};
            if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
                auto* dst = static_cast<uint8_t*>(lr.pBits);
                for (int y = 0; y < kMenuH; ++y) {
                    std::memcpy(dst + y * lr.Pitch, canvas.pixels + y * kMenuW, kMenuW * 4);
                }
                tex->UnlockRect(0);
            }
        }
    }

    void ReleaseD3D() {
        if (tex)        { tex->Release();        tex = nullptr; }
        if (stateBlock) { stateBlock->Release(); stateBlock = nullptr; }
        device = nullptr;
    }

    bool EnsureD3D(IDirect3DDevice9* dev) {
        if (device != dev) {
            ReleaseD3D();
            device = dev;
        }
        canvas.InitGdi();
        if (!tex) {
            if (FAILED(dev->CreateTexture(kMenuW, kMenuH, 1, D3DUSAGE_DYNAMIC,
                                          D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr)) || !tex) {
                return false;
            }
            dirty = true;
        }
        if (!stateBlock) {
            if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &stateBlock)) || !stateBlock) {
                return false;
            }
        }
        return true;
    }

    void Render(IDirect3DDevice9* dev, HWND hWnd) {
        if (!dev || !g_menuOpen.load(std::memory_order_relaxed)) return;

        IDirect3DSurface9* backBuf = nullptr;
        if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) return;

        D3DSURFACE_DESC bb{};
        bool okDesc = SUCCEEDED(backBuf->GetDesc(&bb));
        if (!okDesc || bb.Width < 500 || bb.Height < 720) {
            backBuf->Release();
            return;
        }

        int dstX = 24;
        int dstY = std::max(16, (static_cast<int>(bb.Height) - kMenuH) / 2);

        PollInput(hWnd, dstX, dstY);
        if (!g_menuOpen.load(std::memory_order_relaxed)) {
            backBuf->Release();
            return;
        }

        if (!EnsureD3D(dev)) {
            backBuf->Release();
            return;
        }

        uint64_t nowMs = GetTickCount64();
        if (dirty || (nowMs - lastPaintMs >= 250)) {
            dirty = false;
            lastPaintMs = nowMs;
            Paint(nowMs);
        }

        float x0 = float(dstX) - 0.5f;
        float y0 = float(dstY) - 0.5f;
        float x1 = x0 + float(kMenuW);
        float y1 = y0 + float(kMenuH);
        D3DCOLOR col = D3DCOLOR_ARGB(255, 255, 255, 255);
        MenuVertex verts[4] = {
            { x0, y0, 0.0f, 1.0f, col, 0.0f, 0.0f },
            { x1, y0, 0.0f, 1.0f, col, 1.0f, 0.0f },
            { x0, y1, 0.0f, 1.0f, col, 0.0f, 1.0f },
            { x1, y1, 0.0f, 1.0f, col, 1.0f, 1.0f },
        };

        IDirect3DSurface9* oldRT = nullptr;
        dev->GetRenderTarget(0, &oldRT);
        stateBlock->Capture();

        if (SUCCEEDED(dev->BeginScene())) {
            dev->SetRenderTarget(0, backBuf);
            D3DVIEWPORT9 vp{ 0, 0, bb.Width, bb.Height, 0.0f, 1.0f };
            dev->SetViewport(&vp);

            dev->SetVertexShader(nullptr);
            dev->SetPixelShader(nullptr);
            dev->SetFVF(kMenuFvf);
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

            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(MenuVertex));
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

static TurboMenuRenderer g_menu;

} // namespace

void TurboMenu_Toggle() {
    bool next = !g_menuOpen.load(std::memory_order_relaxed);
    g_menuOpen.store(next, std::memory_order_relaxed);
    if (next) {
        g_menu.dirty = true;
    }
}

bool TurboMenu_IsOpen() {
    return g_menuOpen.load(std::memory_order_relaxed);
}

void TurboMenu_Render(void* pD3DDevice9, HWND hWnd) {
    g_menu.Render(static_cast<IDirect3DDevice9*>(pD3DDevice9), hWnd);
}

void TurboMenu_OnReset() {
    g_menu.ReleaseD3D();
}

void TurboMenu_Shutdown() {
    g_menuOpen.store(false, std::memory_order_relaxed);
    g_menu.Shutdown();
}

bool TurboMenu_Input(HWND, UINT, WPARAM, LPARAM) { return false; }
