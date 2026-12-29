#include "config.h"
#include "updates.h"
#include "console.h"
#include "frame_profile.h"
#include "material_commands.h"
#include <d3d9.h>
#ifdef TURBO_UPDATE_PROBE
#include "update_probe.h"
#endif
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

// ---------------------------------------------------------------------------
// Globals & Logging
// ---------------------------------------------------------------------------
TurboStats  g_stats;
wchar_t     g_moduleDir[MAX_PATH] = {};
uint64_t    g_bootAttachTickMs    = 0;
uint64_t    g_bootCreateDevTickMs = 0;

static CRITICAL_SECTION g_logCs;
static bool             g_logReady = false;
static FILE*            g_logFile  = nullptr;
static uint64_t         g_lastLogFlushTick = 0;

const char* FastJoinModeName(int mode) {
    if (mode >= 2) return "Absurd";
    if (mode == 1) return "Hyper";
    return "Normal";
}

void TurboLogInit() {
    if (g_logReady) return;
    InitializeCriticalSection(&g_logCs);
    wchar_t logPath[MAX_PATH];
    _snwprintf(logPath, MAX_PATH, L"%s\\gmod_turbo.log", g_moduleDir);
    g_logFile = _wfopen(logPath, L"w");
    if (g_logFile) {
        setvbuf(g_logFile, nullptr, _IOFBF, 16384);
    }
    g_lastLogFlushTick = GetTickCount64();
    g_logReady = true;
}

void TurboLog(const char* fmt, ...) {
    if (!g_logReady) return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(g_logFile, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_logFile, fmt, ap);
        va_end(ap);
        fputc('\n', g_logFile);
        // Never call synchronous fflush() from Render/Main hot paths — WatcherThread flushes on E-core!
    }
    LeaveCriticalSection(&g_logCs);
}

void TurboLogFlush() {
    if (!g_logReady || !g_logFile) return;
    EnterCriticalSection(&g_logCs);
    fflush(g_logFile);
    g_lastLogFlushTick = GetTickCount64();
    LeaveCriticalSection(&g_logCs);
}

using Tier0MsgFn = void (*)(const char*, ...);
void TurboConsoleMsg(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    TurboLog("[CONSOLE] %s", buf);

    HMODULE hTier0 = GetModuleHandleA("tier0.dll");
    if (hTier0) {
        auto fnMsg = reinterpret_cast<Tier0MsgFn>(GetProcAddress(hTier0, "Msg"));
        if (fnMsg) {
            fnMsg("%s\n", buf);
        }
    }
}

// ---------------------------------------------------------------------------
// Backend d3d9.dll (Vulkan auto-check -> DXVK 3.2 -> fallback System32\d3d9.dll)
// ---------------------------------------------------------------------------
using FnDirect3DCreate9      = IDirect3D9* (WINAPI*)(UINT);
using FnDirect3DCreate9Ex    = HRESULT     (WINAPI*)(UINT, IDirect3D9Ex**);
using FnD3DPERF_BeginEvent   = int         (WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_EndEvent     = int         (WINAPI*)();
using FnD3DPERF_GetStatus    = DWORD       (WINAPI*)();
using FnD3DPERF_QueryRepeat  = BOOL        (WINAPI*)();
using FnD3DPERF_SetMarker    = void        (WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_SetOptions   = void        (WINAPI*)(DWORD);
using FnD3DPERF_SetRegion    = void        (WINAPI*)(D3DCOLOR, LPCWSTR);
using FnShaderValidator      = void*       (WINAPI*)();
using FnPSGPError            = void        (WINAPI*)(void*, UINT, UINT);
using FnPSGPSampleTexture    = void        (WINAPI*)(void*, UINT, float(*)[4], UINT, float(*)[4]);

static HMODULE              g_realD3D9 = nullptr;
struct D3DExports {
    FnDirect3DCreate9    Direct3DCreate9 = nullptr;
    FnDirect3DCreate9Ex  Direct3DCreate9Ex = nullptr;
    FnD3DPERF_BeginEvent D3DPERF_BeginEvent = nullptr;
    FnD3DPERF_EndEvent   D3DPERF_EndEvent = nullptr;
    FnD3DPERF_GetStatus  D3DPERF_GetStatus = nullptr;
    FnD3DPERF_QueryRepeat D3DPERF_QueryRepeat = nullptr;
    FnD3DPERF_SetMarker  D3DPERF_SetMarker = nullptr;
    FnD3DPERF_SetOptions D3DPERF_SetOptions = nullptr;
    FnD3DPERF_SetRegion  D3DPERF_SetRegion = nullptr;
    FnShaderValidator    ShaderValidator = nullptr;
    FnPSGPError          PSGPError = nullptr;
    FnPSGPSampleTexture  PSGPSampleTexture = nullptr;
};
static D3DExports nativeApi, dxvkApi;
static std::atomic<const D3DExports*> published{&nativeApi};
static std::recursive_mutex factoryLock;
static bool factoryCreated=false;

static INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;

static bool IsVulkanRuntimePresent() {
    HMODULE hVk = LoadLibraryW(L"vulkan-1.dll");
    if (!hVk) return false;
    bool ok = GetProcAddress(hVk, "vkCreateInstance") != nullptr;
    FreeLibrary(hVk);
    return ok;
}

static bool LoadD3D9Exports(HMODULE h,D3DExports& table) {
    if (!h) return false;
    table.Direct3DCreate9    = reinterpret_cast<FnDirect3DCreate9>(GetProcAddress(h, "Direct3DCreate9"));
    table.Direct3DCreate9Ex  = reinterpret_cast<FnDirect3DCreate9Ex>(GetProcAddress(h, "Direct3DCreate9Ex"));
    table.D3DPERF_BeginEvent = reinterpret_cast<FnD3DPERF_BeginEvent>(GetProcAddress(h, "D3DPERF_BeginEvent"));
    table.D3DPERF_EndEvent   = reinterpret_cast<FnD3DPERF_EndEvent>(GetProcAddress(h, "D3DPERF_EndEvent"));
    table.D3DPERF_GetStatus  = reinterpret_cast<FnD3DPERF_GetStatus>(GetProcAddress(h, "D3DPERF_GetStatus"));
    table.D3DPERF_QueryRepeat= reinterpret_cast<FnD3DPERF_QueryRepeat>(GetProcAddress(h, "D3DPERF_QueryRepeatFrame"));
    table.D3DPERF_SetMarker  = reinterpret_cast<FnD3DPERF_SetMarker>(GetProcAddress(h, "D3DPERF_SetMarker"));
    table.D3DPERF_SetOptions = reinterpret_cast<FnD3DPERF_SetOptions>(GetProcAddress(h, "D3DPERF_SetOptions"));
    table.D3DPERF_SetRegion  = reinterpret_cast<FnD3DPERF_SetRegion>(GetProcAddress(h, "D3DPERF_SetRegion"));
    table.ShaderValidator    = reinterpret_cast<FnShaderValidator>(GetProcAddress(h, "Direct3DShaderValidatorCreate9"));
    table.PSGPError          = reinterpret_cast<FnPSGPError>(GetProcAddress(h, "PSGPError"));
    table.PSGPSampleTexture  = reinterpret_cast<FnPSGPSampleTexture>(GetProcAddress(h, "PSGPSampleTexture"));
    if (!table.Direct3DCreate9) return false;
    published.store(&table,std::memory_order_release);
    return true;
}

static bool LoadNativeBackend() {
    wchar_t sysDir[MAX_PATH]{};
    auto n=GetSystemDirectoryW(sysDir,MAX_PATH);
    if (!n || n>=MAX_PATH-10) return false;
    std::wstring path=std::wstring(sysDir)+L"\\d3d9.dll";
    auto lib=LoadLibraryW(path.c_str());
    if (!LoadD3D9Exports(lib,nativeApi)) {
        if (lib) FreeLibrary(lib);
        return false;
    }
    // Other callers may still be executing a profiling export. Never
    // unload the previous backend while an old export table is reachable.
    g_realD3D9=lib;
    g_stats.dxvk_active.store(false,std::memory_order_release);
    TurboLog("Loaded native Windows D3D9 backend: %ls", path.c_str());
    return true;
}
static bool RetryNative(UINT version) {
    if (factoryCreated || version!=D3D_SDK_VERSION || published.load()!=&dxvkApi) return false;
    TurboLog("DXVK factory unavailable. Retrying on Windows D3D9.");
    return LoadNativeBackend();
}

static BOOL CALLBACK InitBackendOnce(PINIT_ONCE, PVOID, PVOID*) {
    // Installed device callbacks and outstanding slab blocks require this
    // proxy to outlive the engine. Pin once, outside DllMain.
    HMODULE self=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN|GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&InitBackendOnce),&self)) return FALSE;
    TurboLogInit();
    TurboLog("============================================================");
    TurboLog("GMod Turbo x64 " TURBO_VERSION " | FastBoot, repeat joins and live Workshop streaming");
    TurboLog("Module directory: %ls", g_moduleDir);
    TurboLoadConfig();

    // Activate lock-free TLS small-object slab allocator on tier0.dll g_pMemAlloc as early as possible
    if (g_cfg.enable_slab_allocator) {
        MemTurbo_Init();
    }

    // FastBoot v2: inject verified fast-startup flags (-novid -nohltv -nopreload...) into tier0 CommandLine()
    // BEFORE engine.dll::Host_Init reads them!
    if (g_cfg.enable_fast_boot) {
        FastBoot_InjectCommandLine();
    }

    if (g_cfg.use_dxvk) {
        if (!IsVulkanRuntimePresent()) {
            TurboLog("WARNING: vulkan-1.dll not available on this GPU/driver — auto-falling back to native Windows D3D9.");
        } else {
            wchar_t confPath[MAX_PATH];
            _snwprintf(confPath, MAX_PATH, L"%s\\dxvk.conf", g_moduleDir);
            if (GetFileAttributesW(confPath) != INVALID_FILE_ATTRIBUTES) {
                if (GetEnvironmentVariableW(L"DXVK_CONFIG_FILE", nullptr, 0) == 0) {
                    SetEnvironmentVariableW(L"DXVK_CONFIG_FILE", confPath);
                    TurboLog("Set DXVK_CONFIG_FILE=%ls", confPath);
                }
            }
            if (GetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", nullptr, 0) == 0) {
                SetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", g_moduleDir);
            }

            wchar_t dxvkPath[MAX_PATH];
            _snwprintf(dxvkPath, MAX_PATH, L"%s\\d3d9_dxvk.dll", g_moduleDir);
            if (GetFileAttributesW(dxvkPath) != INVALID_FILE_ATTRIBUTES) {
                g_realD3D9 = LoadLibraryW(dxvkPath);
                if (g_realD3D9 && LoadD3D9Exports(g_realD3D9,dxvkApi)) {
                    g_stats.dxvk_active.store(true, std::memory_order_relaxed);
                    TurboLog("Loaded DXVK Vulkan backend: %ls", dxvkPath);
                } else {
                    TurboLog("WARNING: Failed to load %ls (err=%lu), falling back to System32 d3d9.dll",
                             dxvkPath, GetLastError());
                    if (g_realD3D9) { FreeLibrary(g_realD3D9); g_realD3D9 = nullptr; }
                }
            } else {
                TurboLog("d3d9_dxvk.dll not found at %ls, using System32 d3d9.dll", dxvkPath);
            }
        }
    }

    if (!g_realD3D9 && !LoadNativeBackend()) {
        TurboLog("D3D9 initialization failed.");
        return FALSE;
    }

    EnginePatch_Init();

    TurboLogFlush();
    return TRUE;
}

static void EnsureBackendLoaded() {
    InitOnceExecuteOnce(&g_initOnce, InitBackendOnce, nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// VTable Patch Helper
// ---------------------------------------------------------------------------
static std::mutex g_vtableMutex;

template <typename Fn>
static bool PatchVTableSlot(void* obj, size_t index, Fn hookFn, Fn* origOut) {
    if (!obj) return false;
    void** vt = *reinterpret_cast<void***>(obj);
    if (!vt) return false;
    void* current = vt[index];
    if (current == reinterpret_cast<void*>(hookFn)) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(&vt[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    if (*origOut == nullptr) {
        *origOut = reinterpret_cast<Fn>(current);
    }
    vt[index] = reinterpret_cast<void*>(hookFn);
    VirtualProtect(&vt[index], sizeof(void*), oldProt, &oldProt);
    return true;
}

// ---------------------------------------------------------------------------
// L1 D3D9 POD State + Shader Constant + Viewport/Scissor Cache
// Snapshot scoped to one command producer and one D3D device.
// ---------------------------------------------------------------------------
static material::CommandEpoch g_materialEpoch;
struct D3D9StateCache {
    IDirect3DDevice9* device   = nullptr;
    uint64_t epoch = 0;

    uint32_t rsVal[256];
    uint8_t  rsValid[256];

    uint32_t ssVal[16][16];
    uint8_t  ssValid[16][16];

    uint32_t tssVal[8][36];
    uint8_t  tssValid[8][36];

    DWORD    fvfVal   = 0;
    bool     fvfValid = false;

    D3DVIEWPORT9 viewportVal{};
    bool         viewportValid = false;

    RECT         scissorVal{};
    bool         scissorValid = false;

    // Bitwise shader float4 constant caches (Vertex Shader c0..c255, Pixel Shader c0..c223)
    alignas(16) uint32_t vsConstF[256][4];
    uint8_t              vsConstValid[256];

    alignas(16) uint32_t psConstF[224][4];
    uint8_t              psConstValid[224];

    // v3.2 Expanded Resource & Shader Pipeline Cache
    IDirect3DBaseTexture9* textures[16];
    uint8_t                texValid[16];
    IDirect3DVertexDeclaration9* vdecl = nullptr;
    bool                   vdeclValid  = false;
    IDirect3DVertexShader9* vs         = nullptr;
    bool                   vsValid     = false;
    IDirect3DPixelShader9* ps          = nullptr;
    bool                   psValid     = false;
    IDirect3DIndexBuffer9* ib          = nullptr;
    bool                   ibValid     = false;
    struct StreamBinding { IDirect3DVertexBuffer9* vb; UINT off; UINT stride; };
    StreamBinding          streams[4];
    uint8_t                streamValid[4];
    BOOL                   vsConstB[16];
    uint8_t                vsConstBValid[16];
    BOOL                   psConstB[16];
    uint8_t                psConstBValid[16];

    void InvalidatePerFrameResources() {
        // Do not carry pointer identities into another frame.
        std::memset(texValid,    0, sizeof(texValid));
        std::memset(streamValid, 0, sizeof(streamValid));
        ibValid = vdeclValid = vsValid = psValid = fvfValid = false;
    }

    void Invalidate(IDirect3DDevice9* dev = nullptr) {
        device = dev;
        std::memset(rsValid,      0, sizeof(rsValid));
        std::memset(ssValid,      0, sizeof(ssValid));
        std::memset(tssValid,     0, sizeof(tssValid));
        std::memset(vsConstValid, 0, sizeof(vsConstValid));
        std::memset(psConstValid, 0, sizeof(psConstValid));
        std::memset(texValid,     0, sizeof(texValid));
        std::memset(streamValid,  0, sizeof(streamValid));
        std::memset(vsConstBValid,0, sizeof(vsConstBValid));
        std::memset(psConstBValid,0, sizeof(psConstBValid));
        fvfValid      = false;
        viewportValid = false;
        scissorValid  = false;
        vdeclValid    = false;
        vsValid       = false;
        psValid       = false;
        ibValid       = false;
        g_stats.state_cache_invalidations.fetch_add(1, std::memory_order_relaxed);
    }

    inline bool CheckOwnerState(IDirect3DDevice9*) const {
        return g_cfg.enable_state_cache && !g_materialEpoch.recording.load(std::memory_order_acquire);
    }
    inline bool CheckOwnerConst(IDirect3DDevice9*) const {
        return g_cfg.enable_shader_const_cache && !g_materialEpoch.recording.load(std::memory_order_acquire);
    }
    inline bool CheckOwnerRes(IDirect3DDevice9*) const {
        return g_cfg.enable_resource_cache && !g_materialEpoch.recording.load(std::memory_order_acquire);
    }
};

static thread_local D3D9StateCache g_cache{};
struct MaterialCommand {
    material::CommandEpoch::Use use{g_materialEpoch,g_cache.epoch};
    explicit MaterialCommand(IDirect3DDevice9* dev) {
        static thread_local uint64_t lastConfig=0;
        const auto revision=g_configEpoch.load(std::memory_order_acquire);
        if (use.changed || g_cache.device!=dev || lastConfig!=revision) {
            lastConfig=revision;
            g_cache.Invalidate(dev);
        }
    }
};
static thread_local material::Counters g_calls;

// ---------------------------------------------------------------------------
// IDirect3DStateBlock9::Apply Hook
// ---------------------------------------------------------------------------
using FnSB_Apply = HRESULT (STDMETHODCALLTYPE*)(IDirect3DStateBlock9*);
static FnSB_Apply g_origSB_Apply = nullptr;

static HRESULT STDMETHODCALLTYPE Hook_SB_Apply(IDirect3DStateBlock9* self) {
    g_materialEpoch.invalidate();
    const auto hr=g_origSB_Apply(self);
    g_materialEpoch.invalidate();
    return hr;
}

static void HookStateBlock(IDirect3DStateBlock9* sb) {
    if (!sb) return;
    std::lock_guard<std::mutex> lk(g_vtableMutex);
    PatchVTableSlot(sb, 5, Hook_SB_Apply, &g_origSB_Apply);
}

// ---------------------------------------------------------------------------
// IDirect3DDevice9 / Ex VTable Hooks
// ---------------------------------------------------------------------------
using FnReset               = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using FnPresent             = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using FnSetRenderTarget     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using FnSetViewport         = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using FnSetRenderState      = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
using FnCreateStateBlock    = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DSTATEBLOCKTYPE, IDirect3DStateBlock9**);
using FnBeginStateBlock     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using FnEndStateBlock       = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DStateBlock9**);
using FnSetTexStageState    = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD);
using FnSetSamplerState     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using FnSetScissorRect      = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*);
using FnDrawPrimitive       = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using FnDrawIndexedPrim     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using FnDrawPrimitiveUP     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using FnDrawIndexedPrimUP   = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);
using FnSetFVF              = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD);
using FnSetTexture          = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using FnSetVertexDecl       = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
using FnSetVertexShader     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using FnSetVSConstF         = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
using FnSetVSConstB         = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const BOOL*, UINT);
using FnSetStreamSource     = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
using FnSetIndices          = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*);
using FnSetPixelShader      = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using FnSetPSConstF         = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
using FnSetPSConstB         = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const BOOL*, UINT);
using FnPresentEx           = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
using FnResetEx             = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);

static FnReset              g_origReset             = nullptr;
static FnPresent            g_origPresent           = nullptr;
static FnSetRenderTarget    g_origSetRenderTarget   = nullptr;
static FnSetViewport        g_origSetViewport       = nullptr;
static FnSetRenderState     g_origSetRenderState    = nullptr;
static FnCreateStateBlock   g_origCreateStateBlock  = nullptr;
static FnBeginStateBlock    g_origBeginStateBlock   = nullptr;
static FnEndStateBlock      g_origEndStateBlock     = nullptr;
static FnSetTexStageState   g_origSetTexStageState  = nullptr;
static FnSetSamplerState    g_origSetSamplerState   = nullptr;
static FnSetScissorRect     g_origSetScissorRect    = nullptr;
static FnDrawPrimitive      g_origDrawPrimitive     = nullptr;
static FnDrawIndexedPrim    g_origDrawIndexedPrim   = nullptr;
static FnDrawPrimitiveUP    g_origDrawPrimitiveUP   = nullptr;
static FnDrawIndexedPrimUP  g_origDrawIndexedPrimUP = nullptr;
static FnSetFVF             g_origSetFVF            = nullptr;
static FnSetTexture         g_origSetTexture        = nullptr;
static FnSetVertexDecl      g_origSetVertexDecl     = nullptr;
static FnSetVertexShader    g_origSetVertexShader   = nullptr;
static FnSetVSConstF        g_origSetVSConstF       = nullptr;
static FnSetVSConstB        g_origSetVSConstB       = nullptr;
static FnSetStreamSource    g_origSetStreamSource   = nullptr;
static FnSetIndices         g_origSetIndices        = nullptr;
static FnSetPixelShader     g_origSetPixelShader    = nullptr;
static FnSetPSConstF        g_origSetPSConstF       = nullptr;
static FnSetPSConstB        g_origSetPSConstB       = nullptr;
static FnPresentEx          g_origPresentEx         = nullptr;
static FnResetEx            g_origResetEx           = nullptr;

static std::atomic<HWND> g_deviceFocusHwnd{nullptr};
// Device hooks may also see a secondary device. All overlay resources
// and the input queue have one consumer, including across Reset/ResetEx.
static std::recursive_mutex g_overlayLock;
static thread_local bool g_overlayBusy=false;
struct OverlayCall {
    bool previous;
    OverlayCall():previous(g_overlayBusy) { g_overlayBusy=true; }
    ~OverlayCall() { g_overlayBusy=previous; }
};

// ---------------------------------------------------------------------------
// Zero-Flicker Borderless Fullscreen Helper (CreateDevice / CreateDeviceEx / Reset / ResetEx)
// Converts Exclusive Fullscreen (pp->Windowed == FALSE) into a native-resolution
// borderless WS_POPUP window so the monitor never performs a 1-2s black-screen
// display-mode switch on launch or Alt-Tab!
// ---------------------------------------------------------------------------
static bool PrepareBorderlessPresentParams(HWND focusWnd, const D3DPRESENT_PARAMETERS* ppIn,
                                           D3DPRESENT_PARAMETERS& ppOut, D3DDISPLAYMODEEX*& modeInOut,
                                           const char* callerTag) {
    if (!ppIn) return false;
    ppOut = *ppIn;
    if (!g_cfg.enable_borderless_fullscreen) return false;

    HWND hWnd = ppOut.hDeviceWindow ? ppOut.hDeviceWindow : focusWnd;
    if (!hWnd || !IsWindow(hWnd)) return false;

    int monX = 0, monY = 0;
    DWORD monW = 0, monH = 0;
    HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        monX = mi.rcMonitor.left;
        monY = mi.rcMonitor.top;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
            monW = dm.dmPelsWidth;
            monH = dm.dmPelsHeight;
        } else {
            monW = static_cast<DWORD>(mi.rcMonitor.right - mi.rcMonitor.left);
            monH = static_cast<DWORD>(mi.rcMonitor.bottom - mi.rcMonitor.top);
        }
    }
    if (monW < 640 || monH < 480) return false;

    auto applyPopupStyle = [&]() {
        LONG_PTR style   = GetWindowLongPtrW(hWnd, GWL_STYLE);
        LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
        LONG_PTR newStyle = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER))
                          | WS_POPUP | WS_VISIBLE;
        LONG_PTR newEx = exStyle & ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE);
        if (newStyle != style)   SetWindowLongPtrW(hWnd, GWL_STYLE, newStyle);
        if (newEx    != exStyle) SetWindowLongPtrW(hWnd, GWL_EXSTYLE, newEx);
        SetWindowPos(hWnd, HWND_TOP, monX, monY, static_cast<int>(monW), static_cast<int>(monH),
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    };

    if (!ppOut.Windowed) {
        UINT reqW = ppOut.BackBufferWidth;
        UINT reqH = ppOut.BackBufferHeight;
        ppOut.Windowed = TRUE;
        ppOut.FullScreen_RefreshRateInHz = 0; // Required by D3D9 spec when Windowed == TRUE
        if (ppOut.BackBufferWidth == 0 || ppOut.BackBufferHeight == 0) {
            ppOut.BackBufferWidth  = monW;
            ppOut.BackBufferHeight = monH;
        }
        modeInOut = nullptr; // Required by D3D9Ex spec when Windowed == TRUE
        applyPopupStyle();
        TurboLog("BorderlessFullscreen [%s]: Converted Exclusive Fullscreen (%ux%u) -> Borderless Windowed (%lux%lu at %d,%d) — zero black-screen flicker!",
                 callerTag, reqW, reqH, static_cast<unsigned long>(monW), static_cast<unsigned long>(monH), monX, monY);
        return true;
    }

    // Already windowed (e.g. via injected -windowed -noborder): ensure pixel-exact borderless placement if native size
    if (ppOut.BackBufferWidth == monW && ppOut.BackBufferHeight == monH) {
        applyPopupStyle();
    }
    return false;
}

static HRESULT STDMETHODCALLTYPE Hook_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    MaterialCommand command(dev);
    std::lock_guard<std::recursive_mutex> ownership(g_overlayLock);
    OverlayCall resetting;
    LoadingHud_OnReset();
    TurboMenu_OnReset();
    SurfaceTurbo_OnReset();
    g_materialEpoch.invalidate();
    if (pp && g_cfg.enable_borderless_fullscreen) {
        D3DPRESENT_PARAMETERS localPp{};
        D3DDISPLAYMODEEX* dummyMode = nullptr;
        PrepareBorderlessPresentParams(g_deviceFocusHwnd, pp, localPp, dummyMode, "Reset");
        return g_origReset(dev, &localPp);
    }
    return g_origReset(dev, pp);
}

static HRESULT STDMETHODCALLTYPE Hook_ResetEx(IDirect3DDevice9Ex* dev, D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* mode) {
    MaterialCommand command(dev);
    std::lock_guard<std::recursive_mutex> ownership(g_overlayLock);
    OverlayCall resetting;
    LoadingHud_OnReset();
    TurboMenu_OnReset();
    SurfaceTurbo_OnReset();
    g_materialEpoch.invalidate();
    if (pp && g_cfg.enable_borderless_fullscreen) {
        D3DPRESENT_PARAMETERS localPp{};
        D3DDISPLAYMODEEX* localMode = mode;
        PrepareBorderlessPresentParams(g_deviceFocusHwnd, pp, localPp, localMode, "ResetEx");
        return g_origResetEx(dev, &localPp, localMode);
    }
    return g_origResetEx(dev, pp, mode);
}

static void RenderOverlays(IDirect3DDevice9* dev, HWND wnd) {
    if (g_overlayBusy) return;
    std::unique_lock<std::recursive_mutex> ownership(g_overlayLock,std::try_to_lock);
    if (!ownership.owns_lock()) return;
    OverlayCall drawing;
    LoadingHud_Render(dev);
    const auto focus=g_deviceFocusHwnd.load(std::memory_order_acquire);
    console::attach(focus); // F11 text input also uses the game window.
    TurboMenu_Render(dev, wnd ? wnd : focus);
#ifdef TURBO_UPDATE_PROBE
    update_probe::tick(dev);
#endif
}

// A call issued to a lost device does not confirm a successful update.
static HRESULT RecordPresentResult(HRESULT result) {
    if(result==D3D_OK && g_stats.startupPresents.load(std::memory_order_relaxed)<30 &&
       g_stats.startupPresents.fetch_add(1,std::memory_order_relaxed)==29)
        TurboLog("[Updates] 30 successful presents version=%s",TURBO_VERSION);
    return result;
}

static HRESULT STDMETHODCALLTYPE Hook_Present(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    MaterialCommand command(dev);
    g_calls.flush(g_stats);
    EnginePatch_OnPresent(GetCurrentThreadId());
    RenderOverlays(dev,wnd);
    g_cache.InvalidatePerFrameResources();
    frame::Scope timer(frame::Present);
    return RecordPresentResult(g_origPresent(dev, src, dst, wnd, dirty));
}

static HRESULT STDMETHODCALLTYPE Hook_PresentEx(IDirect3DDevice9Ex* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty, DWORD flags) {
    MaterialCommand command(dev);
    g_calls.flush(g_stats);
    EnginePatch_OnPresent(GetCurrentThreadId());
    RenderOverlays(dev,wnd);
    g_cache.InvalidatePerFrameResources();
    frame::Scope timer(frame::Present);
    return RecordPresentResult(g_origPresentEx(dev, src, dst, wnd, dirty, flags));
}

static HRESULT STDMETHODCALLTYPE Hook_SetRenderTarget(IDirect3DDevice9* dev, DWORD idx, IDirect3DSurface9* rt) {
    MaterialCommand command(dev);
    // D3D9 implicitly resets viewport when RT 0 changes — keep viewport cache 100% coherent!
    if (idx == 0) {
        g_cache.viewportValid = false;
        g_cache.scissorValid = false;
    }
    return g_origSetRenderTarget(dev, idx, rt);
}

static HRESULT STDMETHODCALLTYPE Hook_SetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    if (vp && g_cache.CheckOwnerState(dev)) {
        if (g_cache.viewportValid && std::memcmp(&g_cache.viewportVal, vp, sizeof(D3DVIEWPORT9)) == 0) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetViewport(dev, vp);
        if (SUCCEEDED(hr)) {
            g_cache.viewportVal   = *vp;
            g_cache.viewportValid = true;
        }
        return hr;
    }
    return g_origSetViewport(dev, vp);
}

static HRESULT STDMETHODCALLTYPE Hook_SetScissorRect(IDirect3DDevice9* dev, const RECT* rect) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    if (rect && g_cache.CheckOwnerState(dev)) {
        if (g_cache.scissorValid && std::memcmp(&g_cache.scissorVal, rect, sizeof(RECT)) == 0) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetScissorRect(dev, rect);
        if (SUCCEEDED(hr)) {
            g_cache.scissorVal   = *rect;
            g_cache.scissorValid = true;
        }
        return hr;
    }
    return g_origSetScissorRect(dev, rect);
}

static HRESULT STDMETHODCALLTYPE Hook_SetRenderState(IDirect3DDevice9* dev, D3DRENDERSTATETYPE state, DWORD val) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    uint32_t idx = static_cast<uint32_t>(state);
    if (idx < 256 && g_cache.CheckOwnerState(dev)) {
        if (g_cache.rsValid[idx] && g_cache.rsVal[idx] == val) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetRenderState(dev, state, val);
        if (SUCCEEDED(hr)) {
            g_cache.rsVal[idx]   = val;
            g_cache.rsValid[idx] = 1;
        }
        return hr;
    }
    return g_origSetRenderState(dev, state, val);
}

static HRESULT STDMETHODCALLTYPE Hook_SetSamplerState(IDirect3DDevice9* dev, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD val) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    uint32_t t = static_cast<uint32_t>(type);
    if (sampler < 16 && t < 16 && g_cache.CheckOwnerState(dev)) {
        if (g_cache.ssValid[sampler][t] && g_cache.ssVal[sampler][t] == val) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetSamplerState(dev, sampler, type, val);
        if (SUCCEEDED(hr)) {
            g_cache.ssVal[sampler][t]   = val;
            g_cache.ssValid[sampler][t] = 1;
        }
        return hr;
    }
    return g_origSetSamplerState(dev, sampler, type, val);
}

static HRESULT STDMETHODCALLTYPE Hook_SetTexStageState(IDirect3DDevice9* dev, DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD val) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    uint32_t t = static_cast<uint32_t>(type);
    if (stage < 8 && t < 36 && g_cache.CheckOwnerState(dev)) {
        if (g_cache.tssValid[stage][t] && g_cache.tssVal[stage][t] == val) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetTexStageState(dev, stage, type, val);
        if (SUCCEEDED(hr)) {
            g_cache.tssVal[stage][t]   = val;
            g_cache.tssValid[stage][t] = 1;
        }
        return hr;
    }
    return g_origSetTexStageState(dev, stage, type, val);
}

static HRESULT STDMETHODCALLTYPE Hook_SetFVF(IDirect3DDevice9* dev, DWORD fvf) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.states, g_stats.state_calls_total);
    if (g_cache.CheckOwnerState(dev)) {
        if (g_cache.fvfValid && g_cache.fvfVal == fvf) {
            g_calls.add(g_calls.skippedStates, g_stats.state_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetFVF(dev, fvf);
        if (SUCCEEDED(hr)) {
            g_cache.fvfVal   = fvf;
            g_cache.fvfValid = true;
            g_cache.vdeclValid = false;
        }
        return hr;
    }
    g_cache.vdeclValid = false;
    return g_origSetFVF(dev, fvf);
}

static HRESULT STDMETHODCALLTYPE Hook_SetVSConstF(IDirect3DDevice9* dev, UINT startReg, const float* data, UINT count) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.constants, g_stats.const_calls_total);
    if (!g_cache.CheckOwnerConst(dev)) return g_origSetVSConstF(dev,startReg,data,count);
    bool skipped;
    const HRESULT hr = material::upload(g_cache.vsConstF, g_cache.vsConstValid,
        startReg, data, count, g_cfg.trim_material_uploads && g_stats.dxvk_active.load(std::memory_order_relaxed),
        skipped, [&](UINT first, const float* src, UINT n) {
            return g_origSetVSConstF(dev,first,src,n);
        });
    if (skipped) g_calls.add(g_calls.skippedConstants, g_stats.const_calls_filtered);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_SetPSConstF(IDirect3DDevice9* dev, UINT startReg, const float* data, UINT count) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.constants, g_stats.const_calls_total);
    if (!g_cache.CheckOwnerConst(dev)) return g_origSetPSConstF(dev,startReg,data,count);
    bool skipped;
    const HRESULT hr = material::upload(g_cache.psConstF, g_cache.psConstValid,
        startReg, data, count, g_cfg.trim_material_uploads && g_stats.dxvk_active.load(std::memory_order_relaxed),
        skipped, [&](UINT first, const float* src, UINT n) {
            return g_origSetPSConstF(dev,first,src,n);
        });
    if (skipped) g_calls.add(g_calls.skippedConstants, g_stats.const_calls_filtered);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_SetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (stage < 16 && g_cache.CheckOwnerRes(dev)) {
        if (g_cache.texValid[stage] && g_cache.textures[stage] == tex) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetTexture(dev, stage, tex);
        if (SUCCEEDED(hr)) {
            g_cache.textures[stage] = tex;
            g_cache.texValid[stage] = 1;
        }
        return hr;
    }
    return g_origSetTexture(dev, stage, tex);
}

static HRESULT STDMETHODCALLTYPE Hook_SetVertexDecl(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (g_cache.CheckOwnerRes(dev)) {
        if (g_cache.vdeclValid && g_cache.vdecl == decl) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetVertexDecl(dev, decl);
        if (SUCCEEDED(hr)) {
            g_cache.vdecl      = decl;
            g_cache.vdeclValid = true;
            g_cache.fvfValid   = false; // Setting VertexDecl clears FVF in D3D9
        }
        return hr;
    }
    g_cache.fvfValid = false;
    return g_origSetVertexDecl(dev, decl);
}

static HRESULT STDMETHODCALLTYPE Hook_SetVertexShader(IDirect3DDevice9* dev, IDirect3DVertexShader9* shader) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (g_cache.CheckOwnerRes(dev)) {
        if (g_cache.vsValid && g_cache.vs == shader) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetVertexShader(dev, shader);
        if (SUCCEEDED(hr)) {
            g_cache.vs      = shader;
            g_cache.vsValid = true;
        }
        return hr;
    }
    return g_origSetVertexShader(dev, shader);
}

static HRESULT STDMETHODCALLTYPE Hook_SetPixelShader(IDirect3DDevice9* dev, IDirect3DPixelShader9* shader) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (g_cache.CheckOwnerRes(dev)) {
        if (g_cache.psValid && g_cache.ps == shader) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetPixelShader(dev, shader);
        if (SUCCEEDED(hr)) {
            g_cache.ps      = shader;
            g_cache.psValid = true;
        }
        return hr;
    }
    return g_origSetPixelShader(dev, shader);
}

static HRESULT STDMETHODCALLTYPE Hook_SetStreamSource(IDirect3DDevice9* dev, UINT stream, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (stream < 4 && g_cache.CheckOwnerRes(dev)) {
        if (g_cache.streamValid[stream] &&
            g_cache.streams[stream].vb == vb &&
            g_cache.streams[stream].off == off &&
            g_cache.streams[stream].stride == stride) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetStreamSource(dev, stream, vb, off, stride);
        if (SUCCEEDED(hr)) {
            g_cache.streams[stream]     = { vb, off, stride };
            g_cache.streamValid[stream] = 1;
        }
        return hr;
    }
    return g_origSetStreamSource(dev, stream, vb, off, stride);
}

static HRESULT STDMETHODCALLTYPE Hook_SetIndices(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.resources, g_stats.res_calls_total);
    if (g_cache.CheckOwnerRes(dev)) {
        if (g_cache.ibValid && g_cache.ib == ib) {
            g_calls.add(g_calls.skippedResources, g_stats.res_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetIndices(dev, ib);
        if (SUCCEEDED(hr)) {
            g_cache.ib      = ib;
            g_cache.ibValid = true;
        }
        return hr;
    }
    return g_origSetIndices(dev, ib);
}

static HRESULT STDMETHODCALLTYPE Hook_SetVSConstB(IDirect3DDevice9* dev, UINT startReg, const BOOL* data, UINT count) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.constants, g_stats.const_calls_total);
    if (data && count > 0 && startReg < 16 && count <= 16-startReg && g_cache.CheckOwnerConst(dev)) {
        bool allMatch = true;
        for (UINT i = 0; i < count; ++i) {
            if (!g_cache.vsConstBValid[startReg + i] || ((g_cache.vsConstB[startReg + i] != 0) != (data[i] != 0))) {
                allMatch = false;
                break;
            }
        }
        if (allMatch) {
            g_calls.add(g_calls.skippedConstants, g_stats.const_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetVSConstB(dev, startReg, data, count);
        if (SUCCEEDED(hr)) {
            for (UINT i = 0; i < count; ++i) {
                g_cache.vsConstB[startReg + i]      = data[i] ? 1 : 0;
                g_cache.vsConstBValid[startReg + i] = 1;
            }
        }
        return hr;
    }
    return g_origSetVSConstB(dev, startReg, data, count);
}

static HRESULT STDMETHODCALLTYPE Hook_SetPSConstB(IDirect3DDevice9* dev, UINT startReg, const BOOL* data, UINT count) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.constants, g_stats.const_calls_total);
    if (data && count > 0 && startReg < 16 && count <= 16-startReg && g_cache.CheckOwnerConst(dev)) {
        bool allMatch = true;
        for (UINT i = 0; i < count; ++i) {
            if (!g_cache.psConstBValid[startReg + i] || ((g_cache.psConstB[startReg + i] != 0) != (data[i] != 0))) {
                allMatch = false;
                break;
            }
        }
        if (allMatch) {
            g_calls.add(g_calls.skippedConstants, g_stats.const_calls_filtered);
            return D3D_OK;
        }
        HRESULT hr = g_origSetPSConstB(dev, startReg, data, count);
        if (SUCCEEDED(hr)) {
            for (UINT i = 0; i < count; ++i) {
                g_cache.psConstB[startReg + i]      = data[i] ? 1 : 0;
                g_cache.psConstBValid[startReg + i] = 1;
            }
        }
        return hr;
    }
    return g_origSetPSConstB(dev, startReg, data, count);
}

static HRESULT STDMETHODCALLTYPE Hook_CreateStateBlock(IDirect3DDevice9* dev, D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** ppSB) {
    HRESULT hr = g_origCreateStateBlock(dev, type, ppSB);
    if (SUCCEEDED(hr) && ppSB && *ppSB) {
        HookStateBlock(*ppSB);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_BeginStateBlock(IDirect3DDevice9* dev) {
    const bool previous=g_materialEpoch.recording.exchange(true,std::memory_order_acq_rel);
    g_materialEpoch.invalidate();
    const auto hr=g_origBeginStateBlock(dev);
    if (FAILED(hr)) g_materialEpoch.recording.store(previous,std::memory_order_release);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_EndStateBlock(IDirect3DDevice9* dev, IDirect3DStateBlock9** ppSB) {
    HRESULT hr = g_origEndStateBlock(dev, ppSB);
    g_materialEpoch.invalidate();
    if (SUCCEEDED(hr)) g_materialEpoch.recording.store(false,std::memory_order_release);
    if (SUCCEEDED(hr) && ppSB && *ppSB) {
        HookStateBlock(*ppSB);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_DrawPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE pt, UINT start, UINT count) {
    g_calls.add(g_calls.draws, g_stats.draw_calls);
    return g_origDrawPrimitive(dev, pt, start, count);
}

static HRESULT STDMETHODCALLTYPE Hook_DrawIndexedPrim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE pt, INT baseV, UINT minIdx, UINT numV, UINT startIdx, UINT primCount) {
    g_calls.add(g_calls.draws, g_stats.draw_calls);
    return g_origDrawIndexedPrim(dev, pt, baseV, minIdx, numV, startIdx, primCount);
}

static HRESULT STDMETHODCALLTYPE Hook_DrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE pt, UINT count, const void* data, UINT stride) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.draws, g_stats.draw_calls);
    g_cache.streamValid[0] = 0;
    return g_origDrawPrimitiveUP(dev, pt, count, data, stride);
}

static HRESULT STDMETHODCALLTYPE Hook_DrawIndexedPrimUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE pt, UINT minV, UINT numV, UINT primCount, const void* idxData, D3DFORMAT idxFmt, const void* vData, UINT stride) {
    MaterialCommand command(dev);
    g_calls.add(g_calls.draws, g_stats.draw_calls);
    g_cache.streamValid[0] = 0;
    g_cache.ibValid = false;
    return g_origDrawIndexedPrimUP(dev, pt, minV, numV, primCount, idxData, idxFmt, vData, stride);
}

static void HookDeviceVTable(IDirect3DDevice9* dev, bool isEx) {
    if (!dev) return;
    std::lock_guard<std::mutex> lk(g_vtableMutex);
    g_materialEpoch.invalidate();

    bool ok = false;
    ok |= PatchVTableSlot(dev, 16,  Hook_Reset,             &g_origReset);
    ok |= PatchVTableSlot(dev, 17,  Hook_Present,           &g_origPresent);
    ok |= PatchVTableSlot(dev, 37,  Hook_SetRenderTarget,   &g_origSetRenderTarget);
    ok |= PatchVTableSlot(dev, 47,  Hook_SetViewport,       &g_origSetViewport);
    ok |= PatchVTableSlot(dev, 57,  Hook_SetRenderState,    &g_origSetRenderState);
    ok |= PatchVTableSlot(dev, 59,  Hook_CreateStateBlock,  &g_origCreateStateBlock);
    ok |= PatchVTableSlot(dev, 60,  Hook_BeginStateBlock,   &g_origBeginStateBlock);
    ok |= PatchVTableSlot(dev, 61,  Hook_EndStateBlock,     &g_origEndStateBlock);
    ok |= PatchVTableSlot(dev, 65,  Hook_SetTexture,        &g_origSetTexture);
    ok |= PatchVTableSlot(dev, 67,  Hook_SetTexStageState,  &g_origSetTexStageState);
    ok |= PatchVTableSlot(dev, 69,  Hook_SetSamplerState,   &g_origSetSamplerState);
    ok |= PatchVTableSlot(dev, 75,  Hook_SetScissorRect,    &g_origSetScissorRect);
    ok |= PatchVTableSlot(dev, 81,  Hook_DrawPrimitive,     &g_origDrawPrimitive);
    ok |= PatchVTableSlot(dev, 82,  Hook_DrawIndexedPrim,   &g_origDrawIndexedPrim);
    ok |= PatchVTableSlot(dev, 83,  Hook_DrawPrimitiveUP,   &g_origDrawPrimitiveUP);
    ok |= PatchVTableSlot(dev, 84,  Hook_DrawIndexedPrimUP, &g_origDrawIndexedPrimUP);
    ok |= PatchVTableSlot(dev, 87,  Hook_SetVertexDecl,     &g_origSetVertexDecl);
    ok |= PatchVTableSlot(dev, 89,  Hook_SetFVF,            &g_origSetFVF);
    ok |= PatchVTableSlot(dev, 92,  Hook_SetVertexShader,   &g_origSetVertexShader);
    ok |= PatchVTableSlot(dev, 94,  Hook_SetVSConstF,       &g_origSetVSConstF);
    ok |= PatchVTableSlot(dev, 98,  Hook_SetVSConstB,       &g_origSetVSConstB);
    ok |= PatchVTableSlot(dev, 100, Hook_SetStreamSource,   &g_origSetStreamSource);
    ok |= PatchVTableSlot(dev, 104, Hook_SetIndices,        &g_origSetIndices);
    ok |= PatchVTableSlot(dev, 107, Hook_SetPixelShader,    &g_origSetPixelShader);
    ok |= PatchVTableSlot(dev, 109, Hook_SetPSConstF,       &g_origSetPSConstF);
    ok |= PatchVTableSlot(dev, 113, Hook_SetPSConstB,       &g_origSetPSConstB);

    if (isEx) {
        ok |= PatchVTableSlot(dev, 121, Hook_PresentEx, &g_origPresentEx);
        ok |= PatchVTableSlot(dev, 132, Hook_ResetEx,   &g_origResetEx);
    }

    if (ok) {
        TurboLog("Hooked IDirect3DDevice9%s vtable (StateCache=%s, ConstCache=%s, ResCache=%s, Backend=%s)",
                 isEx ? "Ex" : "",
                 g_cfg.enable_state_cache ? "ON" : "OFF",
                 g_cfg.enable_shader_const_cache ? "ON" : "OFF",
                 g_cfg.enable_resource_cache ? "ON" : "OFF",
                 g_stats.dxvk_active.load() ? "DXVK-Vulkan" : "Native-DX9");
    }
}

// ---------------------------------------------------------------------------
// IDirect3D9 / IDirect3D9Ex CreateDevice hooks
// ---------------------------------------------------------------------------
using FnCreateDevice   = HRESULT (STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using FnCreateDeviceEx = HRESULT (STDMETHODCALLTYPE*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*, IDirect3DDevice9Ex**);

static FnCreateDevice   g_origCreateDevice   = nullptr;
static FnCreateDeviceEx g_origCreateDeviceEx = nullptr;

static HRESULT STDMETHODCALLTYPE Hook_CreateDevice(
    IDirect3D9* d3d, UINT adapter, D3DDEVTYPE devType, HWND focusWnd,
    DWORD behaviorFlags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** ppDev)
{
    D3DPRESENT_PARAMETERS localPp{};
    D3DPRESENT_PARAMETERS* usePp = pp;
    if (pp && g_cfg.enable_borderless_fullscreen) {
        D3DDISPLAYMODEEX* dummyMode = nullptr;
        PrepareBorderlessPresentParams(focusWnd, pp, localPp, dummyMode, "CreateDevice");
        usePp = &localPp;
    }
    HRESULT hr = g_origCreateDevice(d3d, adapter, devType, focusWnd, behaviorFlags, usePp, ppDev);
    if (SUCCEEDED(hr) && ppDev && *ppDev) {
        if (g_bootCreateDevTickMs == 0) g_bootCreateDevTickMs = GetTickCount64();
        g_deviceFocusHwnd = (usePp && usePp->hDeviceWindow) ? usePp->hDeviceWindow : focusWnd;
        HookDeviceVTable(*ppDev, false);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateDeviceEx(
    IDirect3D9Ex* d3d, UINT adapter, D3DDEVTYPE devType, HWND focusWnd,
    DWORD behaviorFlags, D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* mode, IDirect3DDevice9Ex** ppDev)
{
    D3DPRESENT_PARAMETERS localPp{};
    D3DPRESENT_PARAMETERS* usePp = pp;
    D3DDISPLAYMODEEX* useMode = mode;
    if (pp && g_cfg.enable_borderless_fullscreen) {
        PrepareBorderlessPresentParams(focusWnd, pp, localPp, useMode, "CreateDeviceEx");
        usePp = &localPp;
    }
    HRESULT hr = g_origCreateDeviceEx(d3d, adapter, devType, focusWnd, behaviorFlags, usePp, useMode, ppDev);
    if (SUCCEEDED(hr) && ppDev && *ppDev) {
        g_deviceFocusHwnd = (usePp && usePp->hDeviceWindow) ? usePp->hDeviceWindow : focusWnd;
        HookDeviceVTable(*ppDev, true);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// Exported d3d9.dll Entrypoints
// ---------------------------------------------------------------------------
extern "C" {

IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    EnsureBackendLoaded();
    std::lock_guard guard(factoryLock);
    auto create=published.load()->Direct3DCreate9;
    IDirect3D9* d3d = create ? create(SDKVersion) : nullptr;
    if (!d3d && RetryNative(SDKVersion)) d3d=nativeApi.Direct3DCreate9(SDKVersion);
    if (d3d) {
        factoryCreated=true;
        std::lock_guard<std::mutex> lk(g_vtableMutex);
        PatchVTableSlot(d3d, 16, Hook_CreateDevice, &g_origCreateDevice);
    }
    return d3d;
}

HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D) {
    EnsureBackendLoaded();
    if (!ppD3D) return D3DERR_INVALIDCALL;
    std::lock_guard guard(factoryLock);
    auto create=published.load()->Direct3DCreate9Ex;
    *ppD3D=nullptr;
    HRESULT hr = create ? create(SDKVersion,ppD3D) : D3DERR_NOTAVAILABLE;
    if ((FAILED(hr) || !*ppD3D) && RetryNative(SDKVersion)) {
        *ppD3D=nullptr;
        hr=nativeApi.Direct3DCreate9Ex ? nativeApi.Direct3DCreate9Ex(SDKVersion,ppD3D) : D3DERR_NOTAVAILABLE;
    }
    if (SUCCEEDED(hr) && *ppD3D) {
        factoryCreated=true;
        std::lock_guard<std::mutex> lk(g_vtableMutex);
        PatchVTableSlot(*ppD3D, 16, Hook_CreateDevice,   &g_origCreateDevice);
        PatchVTableSlot(*ppD3D, 20, Hook_CreateDeviceEx, &g_origCreateDeviceEx);
    }
    return hr;
}

int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    return api->D3DPERF_BeginEvent ? api->D3DPERF_BeginEvent(col, wszName) : 0;
}

int WINAPI D3DPERF_EndEvent() {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    return api->D3DPERF_EndEvent ? api->D3DPERF_EndEvent() : 0;
}

DWORD WINAPI D3DPERF_GetStatus() {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    return api->D3DPERF_GetStatus ? api->D3DPERF_GetStatus() : 0;
}

BOOL WINAPI D3DPERF_QueryRepeatFrame() {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    return api->D3DPERF_QueryRepeat ? api->D3DPERF_QueryRepeat() : FALSE;
}

void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    if (api->D3DPERF_SetMarker) api->D3DPERF_SetMarker(col, wszName);
}

void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    if (api->D3DPERF_SetOptions) api->D3DPERF_SetOptions(dwOptions);
}

void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    if (api->D3DPERF_SetRegion) api->D3DPERF_SetRegion(col, wszName);
}

void* WINAPI Direct3DShaderValidatorCreate9() {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    return api->ShaderValidator ? api->ShaderValidator() : nullptr;
}

void WINAPI PSGPError(void* p, UINT a, UINT b) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    if (api->PSGPError) api->PSGPError(p, a, b);
}

void WINAPI PSGPSampleTexture(void* p, UINT a, float (*b)[4], UINT c, float (*d)[4]) {
    EnsureBackendLoaded();
    const auto* api=published.load(std::memory_order_acquire);
    if (api->PSGPSampleTexture) api->PSGPSampleTexture(p, a, b, c, d);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_bootAttachTickMs = GetTickCount64();
        DisableThreadLibraryCalls(hinst);
        GetModuleFileNameW(hinst, g_moduleDir, MAX_PATH);
        wchar_t* slash = wcsrchr(g_moduleDir, L'\\');
        if (slash) *slash = L'\0';
    } else if (reason == DLL_PROCESS_DETACH) {
        // Loader lock. Do not wait for threads, enter CRT locks or touch D3D.
        MemTurbo_Shutdown();
    }
    return TRUE;
}

} // extern "C"
