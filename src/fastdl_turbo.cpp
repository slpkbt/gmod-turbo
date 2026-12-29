#include "process_storage.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "config.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// GModTurbo v4.4 Parallel FastDL Pre-Downloader (engine.dll CDownloadManager)
//   Stock Source downloads FastDL (sv_downloadurl) files strictly ONE BY ONE
//   (1 HTTP RTT + disk flush per file -> 300 small files = 25-40 seconds!).
//   We RTTI-hook CDownloadManager::Update (vt[1]), read the pending HTTP queue
//   ([self+0x08..+0x18]), and pre-fetch queued files in parallel across 8
//   WinHTTP keep-alive worker threads into garrysmod/download/<serverPath>.
//   When CDownloadManager::StartNewDownload reaches each file, its built-in
//   FileExists() check sees it already on disk and skips it in 0 ms!
//   Zero static winhttp.lib dependency — winhttp.dll is loaded dynamically.
// ---------------------------------------------------------------------------

namespace {

// Minimal WinHTTP typedefs (avoiding <winhttp.h> header conflicts with winsock)
using HINTERNET = void*;
using INTERNET_PORT = WORD;

static constexpr DWORD kWinHttpAccessDefaultProxy = 0;
static constexpr DWORD kWinHttpFlagSecure         = 0x00800000;
static constexpr DWORD kWinHttpQueryStatusCode    = 19;
static constexpr DWORD kWinHttpQueryFlagNumber    = 0x20000000;

using FnWinHttpOpen              = HINTERNET (WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
using FnWinHttpSetTimeouts       = BOOL      (WINAPI*)(HINTERNET, int, int, int, int);
using FnWinHttpConnect           = HINTERNET (WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
using FnWinHttpOpenRequest       = HINTERNET (WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
using FnWinHttpSendRequest       = BOOL      (WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
using FnWinHttpReceiveResponse   = BOOL      (WINAPI*)(HINTERNET, LPVOID);
using FnWinHttpQueryHeaders      = BOOL      (WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
using FnWinHttpReadData          = BOOL      (WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
using FnWinHttpCloseHandle       = BOOL      (WINAPI*)(HINTERNET);

struct WinHttpApi {
    HMODULE                 hMod            = nullptr;
    FnWinHttpOpen           Open            = nullptr;
    FnWinHttpSetTimeouts    SetTimeouts     = nullptr;
    FnWinHttpConnect        Connect         = nullptr;
    FnWinHttpOpenRequest    OpenRequest     = nullptr;
    FnWinHttpSendRequest    SendRequest     = nullptr;
    FnWinHttpReceiveResponse ReceiveResponse = nullptr;
    FnWinHttpQueryHeaders   QueryHeaders    = nullptr;
    FnWinHttpReadData       ReadData        = nullptr;
    FnWinHttpCloseHandle    CloseHandle     = nullptr;

    bool Load() {
        if (hMod) return Open != nullptr;
        hMod = LoadLibraryW(L"winhttp.dll");
        if (!hMod) return false;
        Open            = reinterpret_cast<FnWinHttpOpen>(GetProcAddress(hMod, "WinHttpOpen"));
        SetTimeouts     = reinterpret_cast<FnWinHttpSetTimeouts>(GetProcAddress(hMod, "WinHttpSetTimeouts"));
        Connect         = reinterpret_cast<FnWinHttpConnect>(GetProcAddress(hMod, "WinHttpConnect"));
        OpenRequest     = reinterpret_cast<FnWinHttpOpenRequest>(GetProcAddress(hMod, "WinHttpOpenRequest"));
        SendRequest     = reinterpret_cast<FnWinHttpSendRequest>(GetProcAddress(hMod, "WinHttpSendRequest"));
        ReceiveResponse = reinterpret_cast<FnWinHttpReceiveResponse>(GetProcAddress(hMod, "WinHttpReceiveResponse"));
        QueryHeaders    = reinterpret_cast<FnWinHttpQueryHeaders>(GetProcAddress(hMod, "WinHttpQueryHeaders"));
        ReadData        = reinterpret_cast<FnWinHttpReadData>(GetProcAddress(hMod, "WinHttpReadData"));
        CloseHandle     = reinterpret_cast<FnWinHttpCloseHandle>(GetProcAddress(hMod, "WinHttpCloseHandle"));
        return Open && Connect && OpenRequest && SendRequest && ReceiveResponse && QueryHeaders && ReadData && CloseHandle;
    }
};

static WinHttpApi g_http;

struct ParsedUrl {
    bool         https = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring basePath; // normalized without trailing slash
};

static bool ParseHttpBaseUrl(const std::string& url, ParsedUrl& out) {
    size_t pos = 0;
    if (_strnicmp(url.c_str(), "https://", 8) == 0) {
        out.https = true;
        out.port  = 443;
        pos = 8;
    } else if (_strnicmp(url.c_str(), "http://", 7) == 0) {
        out.https = false;
        out.port  = 80;
        pos = 7;
    } else {
        return false;
    }

    size_t slash = url.find('/', pos);
    std::string hostPort = (slash == std::string::npos) ? url.substr(pos) : url.substr(pos, slash - pos);
    std::string pathPart = (slash == std::string::npos) ? "" : url.substr(slash);
    if (hostPort.empty()) return false;

    size_t colon = hostPort.rfind(':');
    std::string hostStr = hostPort;
    if (colon != std::string::npos) {
        int p = std::atoi(hostPort.c_str() + colon + 1);
        if (p > 0 && p <= 65535) {
            out.port = static_cast<INTERNET_PORT>(p);
            hostStr = hostPort.substr(0, colon);
        }
    }
    if (hostStr.empty()) return false;

    while (!pathPart.empty() && pathPart.back() == '/') pathPart.pop_back();

    auto toWide = [](const std::string& s) -> std::wstring {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        if (n <= 1) return {};
        std::wstring w(n - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        return w;
    };
    out.host     = toWide(hostStr);
    out.basePath = toWide(pathPart);
    return !out.host.empty();
}

static bool IsSafeRelativeGamePath(const char* p) {
    if (!p || !p[0]) return false;
    size_t len = std::strlen(p);
    if (len == 0 || len > 240) return false;
    if (p[0] == '/' || p[0] == '\\' || (len >= 2 && p[1] == ':')) return false;
    if (std::strstr(p, "..") != nullptr) return false;
    // Block dangerous extensions (defense in depth)
    const char* dot = std::strrchr(p, '.');
    if (!dot) return false;
    if (_stricmp(dot, ".exe") == 0 || _stricmp(dot, ".dll") == 0 ||
        _stricmp(dot, ".bat") == 0 || _stricmp(dot, ".cmd") == 0 ||
        _stricmp(dot, ".ps1") == 0 || _stricmp(dot, ".vbs") == 0 ||
        _stricmp(dot, ".scr") == 0 || _stricmp(dot, ".com") == 0 ||
        _stricmp(dot, ".cfg") == 0 || _stricmp(dot, ".asi") == 0) {
        return false;
    }
    return true;
}

static void EnsureParentDirsW(const std::wstring& filePath) {
    const auto end=filePath.find_last_of(L"\\/");
    if (end==std::wstring::npos || end<=3) return;
    // Hundreds of files may share one material directory. Probe the leaf
    // first and walk down from the drive root only if it is missing.
    auto parent=filePath.substr(0,end);
    if (GetFileAttributesW(parent.c_str())!=INVALID_FILE_ATTRIBUTES) return;
    for (size_t i=3;i<end;++i) {
        if (parent[i]!=L'\\' && parent[i]!=L'/') continue;
        const auto separator=parent[i];
        parent[i]=0;
        CreateDirectoryW(parent.c_str(),nullptr);
        parent[i]=separator;
    }
    CreateDirectoryW(parent.c_str(),nullptr);
}

// Read sv_downloadurl via VEngineCvar007/004 without linking tier1
using FnCreateInterface = void* (*)(const char* name, int* ret);
using FnCvarFindVar     = void* (*)(void* icvar, const char* name);

static std::string ReadDownloadUrlConVar() {
    HMODULE hVstd = GetModuleHandleA("vstdlib.dll");
    if (!hVstd) return {};
    auto fnCI = reinterpret_cast<FnCreateInterface>(GetProcAddress(hVstd, "CreateInterface"));
    if (!fnCI) return {};

    bool is007 = true;
    void* icvar = fnCI("VEngineCvar007", nullptr);
    if (!icvar) {
        icvar = fnCI("VEngineCvar004", nullptr);
        is007 = false;
    }
    if (!icvar) return {};

    void** vt = *reinterpret_cast<void***>(icvar);
    size_t findIdx = is007 ? 15 : 12;
    if (!vt || !vt[findIdx]) return {};
    void* pVar = reinterpret_cast<FnCvarFindVar>(vt[findIdx])(icvar, "sv_downloadurl");
    if (!pVar) return {};

    // Source x64 ConVar::m_pParent (+0x38) -> m_pszString (+0x48) (verified in engine_patch.cpp & client.dll 0x59f98!)
    auto* bytes = reinterpret_cast<const uint8_t*>(pVar);
    const uint8_t* parent = *reinterpret_cast<const uint8_t* const*>(bytes + 0x38);
    if (!parent) parent = bytes;
    const char* str = *reinterpret_cast<const char* const*>(parent + 0x48);
    if (!str || !str[0]) return {};
    return std::string(str);
}

struct FastDLTask {
    std::string baseUrl;
    std::string relPath; // e.g. "materials/models/custom/foo.vtf"
    uint64_t generation;
};

static std::mutex                  g_dlMtx;
static std::condition_variable     g_dlCv;
static std::deque<FastDLTask>      g_dlQueue;
static std::unordered_set<std::string> g_dlSeen;
static ProcessStorage<std::vector<std::thread>> g_dlWorkersStorage;
static auto& g_dlWorkers = g_dlWorkersStorage.get();
static std::atomic<bool>           g_dlPoolStarted{false};
static std::atomic<bool>           g_dlStop{false};
static std::atomic<uint64_t>       g_dlGeneration{0};
static std::wstring                g_downloadRoot;
static constexpr size_t kFastDLQueueLimit = 4096;

static bool QueueFastDL(const std::string& base, const char* path, uint64_t generation) {
    // Speculative only. An unqueued request stays with the stock manager.
    if (base.size()>2048) return false;
    try {
        std::lock_guard lock(g_dlMtx);
        if (!g_dlPoolStarted.load() || g_dlStop.load() || generation!=g_dlGeneration.load() ||
            g_dlQueue.size()>=kFastDLQueueLimit) return false;
        if (g_dlSeen.size()>=8192) g_dlSeen.clear();
        auto [key,newRequest] = g_dlSeen.insert(base+"|"+path);
        if (!newRequest) return false;
        try { g_dlQueue.push_back({base,path,generation}); }
        catch (...) { g_dlSeen.erase(key); return false; }
        return true;
    } catch (...) { return false; }
}

static std::wstring GetDownloadRootDir() {
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\download";
    return path;
}

static void FastDLWorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    HINTERNET hSession = g_http.Open(L"Half-Life 2", kWinHttpAccessDefaultProxy, nullptr, nullptr, 0);
    if (!hSession) return;
    if (g_http.SetTimeouts) {
        g_http.SetTimeouts(hSession, 4000, 4000, 6000, 10000);
    }

    HINTERNET hConn = nullptr;
    std::wstring connHost;
    INTERNET_PORT connPort = 0;

    std::vector<uint8_t> buf(64 * 1024);

    for (;;) {
        FastDLTask task{};
        {
            std::unique_lock<std::mutex> lk(g_dlMtx);
            g_dlCv.wait(lk, [] { return g_dlStop.load() || !g_dlQueue.empty(); });
            if (g_dlStop.load()) break;
            task = std::move(g_dlQueue.front());
            g_dlQueue.pop_front();
        }

        const auto current = [&] { return !g_dlStop.load() && task.generation==g_dlGeneration.load(); };
        if (!current()) continue;
        ParsedUrl pu{};
        if (!ParseHttpBaseUrl(task.baseUrl, pu)) continue;

        // Build target disk path: <GarrysMod>\garrysmod\download\<relPath>
        std::wstring relW;
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, task.relPath.c_str(), -1, nullptr, 0);
            if (n <= 1) continue;
            relW.resize(n - 1);
            MultiByteToWideChar(CP_UTF8, 0, task.relPath.c_str(), -1, relW.data(), n);
        }
        std::wstring relWin = relW;
        for (wchar_t& c : relWin) if (c == L'/') c = L'\\';
        std::wstring dstPath = g_downloadRoot + L"\\" + relWin;

        // Already downloaded?
        if (GetFileAttributesW(dstPath.c_str()) != INVALID_FILE_ATTRIBUTES) continue;

        // Reuse keep-alive connection when host:port matches
        if (!hConn || connHost != pu.host || connPort != pu.port) {
            if (hConn) { g_http.CloseHandle(hConn); hConn = nullptr; }
            hConn = g_http.Connect(hSession, pu.host.c_str(), pu.port, 0);
            if (!hConn) continue;
            connHost = pu.host;
            connPort = pu.port;
        }

        std::wstring urlRel;
        urlRel.reserve(relW.size() + 16);
        for (wchar_t c : relW) {
            if (c == L'\\') urlRel.push_back(L'/');
            else if (c == L' ') urlRel.append(L"%20");
            else urlRel.push_back(c);
        }
        std::wstring reqPath = pu.basePath + L"/" + urlRel;

        DWORD flags = pu.https ? kWinHttpFlagSecure : 0;
        HINTERNET hReq = g_http.OpenRequest(hConn, L"GET", reqPath.c_str(), nullptr, nullptr, nullptr, flags);
        if (!hReq) continue;

        bool ok = false;
        if (current() && g_http.SendRequest(hReq, nullptr, 0, nullptr, 0, 0, 0) &&
            current() && g_http.ReceiveResponse(hReq, nullptr) && current()) {
            DWORD statusCode = 0;
            DWORD scSize = sizeof(statusCode);
            if (g_http.QueryHeaders(hReq, kWinHttpQueryStatusCode | kWinHttpQueryFlagNumber,
                                    nullptr, &statusCode, &scSize, nullptr) && statusCode == 200) {
                EnsureParentDirsW(dstPath);
                std::wstring tmpPath = dstPath + L".turbo_dl." + std::to_wstring(GetCurrentProcessId()) +
                                       L"." + std::to_wstring(GetCurrentThreadId());
                HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    uint64_t total = 0;
                    constexpr uint64_t kMaxFileBytes = 64ULL * 1024ULL * 1024ULL;
                    bool writeOk = true;
                    for (;;) {
                        if (!current()) { writeOk = false; break; }
                        DWORD avail = 0;
                        if (!g_http.ReadData(hReq, buf.data(), static_cast<DWORD>(buf.size()), &avail) || !current()) {
                            writeOk = false;
                            break;
                        }
                        if (avail == 0) break;
                        if (total + avail > kMaxFileBytes) { writeOk = false; break; }
                        DWORD wr = 0;
                        if (!WriteFile(hFile, buf.data(), avail, &wr, nullptr) || wr != avail) {
                            writeOk = false;
                            break;
                        }
                        total += avail;
                    }
                    const bool closed = CloseHandle(hFile)!=FALSE;
                    if (closed && writeOk && total > 0) {
                        // Serialize only the final rename with cancellation. No
                        // network call or streamed file write holds this mutex.
                        std::lock_guard lock(g_dlMtx);
                        ok = current() && MoveFileExW(tmpPath.c_str(), dstPath.c_str(), 0);
                    }
                    if (ok) {
                        g_stats.fastdl_prefetched.fetch_add(1, std::memory_order_relaxed);
                        FileSystemTurbo_Invalidate();
                    } else {
                        DeleteFileW(tmpPath.c_str());
                    }
                }
            }
        }
        g_http.CloseHandle(hReq);
    }

    if (hConn) g_http.CloseHandle(hConn);
    g_http.CloseHandle(hSession);
}

static bool EnsureFastDLPool() {
    if (g_dlPoolStarted.load()) return !g_dlStop.load();
    std::lock_guard lock(g_dlMtx);
    if (g_dlStop.load()) return false;
    if (g_dlPoolStarted.load()) return true;
    if (!g_http.Load()) { g_dlStop.store(true); return false; }
    try {
        g_downloadRoot = GetDownloadRootDir();
        CreateDirectoryW(g_downloadRoot.c_str(), nullptr);
        constexpr int kWorkers = 8;
        g_dlWorkers.reserve(kWorkers);
        for (int i=0;i<kWorkers;++i) g_dlWorkers.emplace_back(FastDLWorkerLoop);
    } catch (...) {} // the engine can fetch everything by itself
    g_dlPoolStarted.store(!g_dlWorkers.empty());
    return !g_dlWorkers.empty();
}

// RTTI VTable finder (same pattern as workshop_turbo.cpp)
static void** FindRttiVTable(HMODULE hMod, const char* rttiName) {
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
    uint32_t colPat[4] = { 1u, 0u, 0u, tdRva };
    const uint8_t* colPtr = nullptr;
    sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !colPtr; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 16 <= sLen; off += 4) {
            if (std::memcmp(sStart + off, colPat, 16) == 0) {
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

using FnDownloadManager_Update = void (*)(void* self);
static FnDownloadManager_Update g_origDownloadMgrUpdate = nullptr;
static std::atomic<bool>        g_fastDlHooked{false};
static std::mutex               g_fastDlHookMtx;
static uint64_t                 g_lastDlSweepTick = 0;
static std::string              g_lastDlSource; // download manager thread only

static void Hook_DownloadManager_Update(void* self) {
    if (self && g_cfg.enable_fast_join && g_cfg.enable_fastdl_parallel) {
        uint64_t now = GetTickCount64();
        const bool sweep = now - g_lastDlSweepTick >= 120ULL;
        if (sweep || !g_lastDlSource.empty()) {
            if (sweep) g_lastDlSweepTick = now;
            // Verified CDownloadManager layout in engine.dll (0x191150..0x1911c8):
            //   +0x08: RequestContext** m_queuedRequests
            //   +0x18: int              m_queuedRequests.Count()
            //   RequestContext (0x658B): +0x02 = bAsHTTP, +0x314 = char serverPath[260]
            auto* mgr = reinterpret_cast<const uint8_t*>(self);
            int qCount = *reinterpret_cast<const int*>(mgr + 0x18);
            const uint8_t* const* qArr = *reinterpret_cast<const uint8_t* const* const*>(mgr + 0x08);
            if (qCount <= 0 && !g_lastDlSource.empty()) {
                // Cancellation can precede client Lua and last less than one sweep.
                g_lastDlSource.clear();
                FastDLTurbo_CancelPending();
            } else if (sweep && qCount > 1 && qCount <= 4096 && qArr) {
                std::string dlUrl = ReadDownloadUrlConVar();
                if (dlUrl != g_lastDlSource) {
                    FastDLTurbo_CancelPending();
                    g_lastDlSource = dlUrl;
                }
                const auto generation = g_dlGeneration.load();
                if (dlUrl.size() > 8 &&
                    (_strnicmp(dlUrl.c_str(), "http://", 7) == 0 || _strnicmp(dlUrl.c_str(), "https://", 8) == 0)) {
                    if (!EnsureFastDLPool()) return g_origDownloadMgrUpdate(self);
                    uint32_t added = 0;
                    // Skip index 0 (next active download for stock manager) and pre-fetch index 1..N-1 in parallel!
                    for (int i = 1; i < qCount && added < 256; ++i) {
                        const uint8_t* req = qArr[i];
                        if (!req) continue;
                        // Verified RequestContext layout in engine.dll (0x191193 & 0x191366):
                        //   +0x02 = bIsBZ2 (skip bz2 so stock decoder handles decompression safely)
                        //   +0x03 = bAsHTTP (1 = FastDL HTTP download)
                        //   +0x314 = serverPath
                        if (req[3] == 0 || req[2] != 0) continue;
                        const char* srvPath = reinterpret_cast<const char*>(req + 0x314);
                        if (!IsSafeRelativeGamePath(srvPath)) continue;

                        if (QueueFastDL(dlUrl,srvPath,generation)) ++added;
                    }
                    if (added > 0) {
                        g_dlCv.notify_all();
                        TurboLog("FastDL Turbo: Pre-fetching %u queued files.", added);
                    }
                }
            }
        }
    }
    g_origDownloadMgrUpdate(self);
}

} // namespace

void FastDLTurbo_TryHook() {
    if (!g_cfg.enable_fastdl_parallel || g_fastDlHooked.load(std::memory_order_acquire)) return;
    HMODULE hEng = GetModuleHandleA("engine.dll");
    if (!hEng) return;

    std::lock_guard<std::mutex> lk(g_fastDlHookMtx);
    if (g_fastDlHooked.load(std::memory_order_relaxed)) return;

    void** vt = FindRttiVTable(hEng, ".?AVCDownloadManager@@");
    if (!vt || !vt[1]) {
        g_fastDlHooked.store(true, std::memory_order_release);
        return;
    }

    DWORD oldProt = 0;
    if (VirtualProtect(&vt[1], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origDownloadMgrUpdate = reinterpret_cast<FnDownloadManager_Update>(vt[1]);
        vt[1] = reinterpret_cast<void*>(&Hook_DownloadManager_Update);
        VirtualProtect(&vt[1], sizeof(void*), oldProt, &oldProt);
        g_fastDlHooked.store(true, std::memory_order_release);
        TurboLog("FastDL Turbo v6.0: Hooked engine.dll CDownloadManager::Update (vt[1]=%p -> 8-thread WinHTTP pre-fetcher ready!).",
                 reinterpret_cast<void*>(g_origDownloadMgrUpdate));
    }
}

void FastDLTurbo_CancelPending() {
    std::lock_guard lock(g_dlMtx);
    ++g_dlGeneration;
    g_dlQueue.clear();
    g_dlSeen.clear();
}

void FastDLTurbo_Shutdown() {
    {
        std::lock_guard lock(g_dlMtx);
        if (g_dlStop.exchange(true)) return;
        g_dlQueue.clear();
        g_dlSeen.clear();
    }
    g_dlCv.notify_all();
    for (auto& t : g_dlWorkers) if (t.joinable()) t.join();
    g_dlWorkers.clear();
}
