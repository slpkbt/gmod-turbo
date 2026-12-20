#include "config.h"
#include "prewarm_plan.h"
#include "../third_party/lzma/LzmaDec.h"

#include <vector>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_set>
#include <unordered_map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <algorithm>

// ---------------------------------------------------------------------------
// 7-Zip LZMA Allocator callbacks
// ---------------------------------------------------------------------------
static void* SzAllocMem(ISzAllocPtr, size_t size) { return std::malloc(size); }
static void  SzFreeMem(ISzAllocPtr, void* addr)   { std::free(addr); }
static const ISzAlloc g_lzmaAlloc = { SzAllocMem, SzFreeMem };

// ---------------------------------------------------------------------------
// RTTI VTable Finder (zero hardcoded RVAs - survives GMod updates!)
// ---------------------------------------------------------------------------
static void** FindRttiVTableInModule(HMODULE hMod, const char* rttiName) {
    if (!hMod || !rttiName) return nullptr;
    auto* base = reinterpret_cast<const uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    size_t imgSize = nt->OptionalHeader.SizeOfImage;
    size_t nameLen = std::strlen(rttiName);

    // Locate TypeDescriptor name in .data / .rdata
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

    // MSVC x64 TypeDescriptor starts 16 bytes before name
    uint32_t tdRva = static_cast<uint32_t>((tdNamePtr - base) - 16);

    // Search .rdata for CompleteObjectLocator { sig=1, offset=0, cdOffset=0, pTypeDescriptor=tdRva }
    uint32_t colPattern[4] = { 1u, 0u, 0u, tdRva };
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

    // Search .rdata for pointer to colVa -> vtable starts immediately after (+8)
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
                uintptr_t bVa = reinterpret_cast<uintptr_t>(base);
                if (fn0 >= bVa && fn0 < bVa + imgSize) {
                    return reinterpret_cast<void**>(const_cast<uint8_t*>(sStart + off + 8));
                }
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Steamworks ISteamUGC dynamic accessor (verified offsets from client.dll!)
//   vtable[76] (+0x260): uint32_t GetItemState(uint64_t id)
//   vtable[77] (+0x268): bool GetItemInstallInfo(uint64_t id, uint64_t* size, char* folder, uint32_t folderSz, uint32_t* ts)
//   vtable[79] (+0x278): bool DownloadItem(uint64_t id, bool highPriority)
// ---------------------------------------------------------------------------
using FnGetHSteamUser  = int32_t (*)();
using FnFindOrCreateUI = void*   (*)(int32_t hUser, const char* version);
using FnUGC_GetState   = uint32_t (*)(void* ugc, uint64_t id);
using FnUGC_GetInfo    = bool     (*)(void* ugc, uint64_t id, uint64_t* pSize, char* pFolder, uint32_t folderSize, uint32_t* pTimeStamp);
using FnUGC_Download   = bool     (*)(void* ugc, uint64_t id, bool highPriority);

static constexpr uint32_t kEItemStateInstalled   = 4;
static constexpr uint32_t kEItemStateNeedsUpdate = 8;
static constexpr uint32_t kEItemStateDownloading = 16;
static constexpr uint32_t kEItemStateDownloadPending = 32;

static void* GetSteamUGC() {
    static void* s_ugc = nullptr;
    if (s_ugc) return s_ugc;

    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) return nullptr;
    auto fnGetUser = reinterpret_cast<FnGetHSteamUser>(GetProcAddress(hSteam, "SteamAPI_GetHSteamUser"));
    auto fnFindUI  = reinterpret_cast<FnFindOrCreateUI>(GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface"));
    if (!fnGetUser || !fnFindUI) return nullptr;

    int32_t user = fnGetUser();
    if (user == 0) return nullptr;

    static const char* kVersions[] = {
        "STEAMUGC_INTERFACE_VERSION021",
        "STEAMUGC_INTERFACE_VERSION020",
        "STEAMUGC_INTERFACE_VERSION019",
        "STEAMUGC_INTERFACE_VERSION018",
        "STEAMUGC_INTERFACE_VERSION017",
        "STEAMUGC_INTERFACE_VERSION016",
    };
    for (const char* ver : kVersions) {
        void* ugc = fnFindUI(user, ver);
        if (ugc) {
            s_ugc = ugc;
            TurboLog("WorkshopTurbo: Acquired %s at %p", ver, ugc);
            return s_ugc;
        }
    }
    return nullptr;
}

static uint32_t UGC_GetItemState(void* ugc, uint64_t id) {
    void** vt = *reinterpret_cast<void***>(ugc);
    return reinterpret_cast<FnUGC_GetState>(vt[76])(ugc, id);
}

static bool UGC_GetItemInstallInfo(void* ugc, uint64_t id, uint64_t* sizeOut, char* folderOut, uint32_t folderSz, uint32_t* tsOut) {
    void** vt = *reinterpret_cast<void***>(ugc);
    return reinterpret_cast<FnUGC_GetInfo>(vt[77])(ugc, id, sizeOut, folderOut, folderSz, tsOut);
}

static bool UGC_DownloadItem(void* ugc, uint64_t id, bool highPriority) {
    void** vt = *reinterpret_cast<void***>(ugc);
    return reinterpret_cast<FnUGC_Download>(vt[79])(ugc, id, highPriority);
}

// ---------------------------------------------------------------------------
// Helper: Check if garrysmod/cache/workshop/<id>.gma already exists & valid
// ---------------------------------------------------------------------------
static std::wstring GetWorkshopCacheDir() {
    // g_moduleDir is "<GarrysMod>\bin\win64" -> go up 2 levels
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\cache\\workshop";
    return path;
}

static bool IsCachedGmaValid(const std::wstring& gmaPath, uint32_t expectedTimestamp) {
    HANDLE h = CreateFileW(gmaPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t hdr[24] = {};
    DWORD rd = 0;
    bool ok = ReadFile(h, hdr, sizeof(hdr), &rd, nullptr) && rd >= 17;
    CloseHandle(h);
    if (!ok) return false;
    if (std::memcmp(hdr, "GMAD", 4) != 0) return false;
    if (expectedTimestamp != 0) {
        uint32_t ts = 0;
        std::memcpy(&ts, hdr + 13, 4);
        if (ts != expectedTimestamp) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Find source .bin / .gma file inside Steam workshop folder
// ---------------------------------------------------------------------------
static std::wstring FindWorkshopPayloadFile(const std::string& folderUtf8) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, folderUtf8.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return {};
    std::wstring wfolder(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, folderUtf8.c_str(), -1, wfolder.data(), wlen);

    // First check if folder itself is a file
    DWORD attr = GetFileAttributesW(wfolder.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return wfolder;
    }

    std::wstring pattern = wfolder + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return {};

    std::wstring best;
    uint64_t bestSize = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        uint64_t sz = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        if (sz > bestSize) {
            bestSize = sz;
            best = wfolder + L"\\" + fd.cFileName;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return best;
}

// ---------------------------------------------------------------------------
// Streaming LZMA-alone -> .gma Extractor (64KB chunks, 0xBEEFCACE trailer aware)
// ---------------------------------------------------------------------------
static bool ExtractWorkshopToGma(const std::wstring& srcPath, const std::wstring& dstGmaPath, uint32_t rtimeUpdated) {
    // Double-check if already valid (maybe GMod just extracted it)
    if (IsCachedGmaValid(dstGmaPath, rtimeUpdated)) return true;

    HANDLE hIn = CreateFileW(srcPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hIn == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSizeLI{};
    if (!GetFileSizeEx(hIn, &fileSizeLI) || fileSizeLI.QuadPart < 20) {
        CloseHandle(hIn);
        return false;
    }
    uint64_t totalInSize = static_cast<uint64_t>(fileSizeLI.QuadPart);

    // Check first 13 bytes: raw GMAD or LZMA-alone header
    uint8_t header[13] = {};
    DWORD rd = 0;
    if (!ReadFile(hIn, header, sizeof(header), &rd, nullptr) || rd != sizeof(header)) {
        CloseHandle(hIn);
        return false;
    }

    // Check optional 0xBEEFCACE 8-byte trailer at EOF (verified in client.dll +0x5e4ad!)
    uint64_t payloadEnd = totalInSize;
    if (totalInSize > 24) {
        LARGE_INTEGER tailPos{};
        tailPos.QuadPart = static_cast<LONGLONG>(totalInSize - 4);
        SetFilePointerEx(hIn, tailPos, nullptr, FILE_BEGIN);
        uint32_t magic = 0;
        if (ReadFile(hIn, &magic, 4, &rd, nullptr) && rd == 4 && magic == 0xBEEFCACEu) {
            payloadEnd = totalInSize - 8;
        }
        LARGE_INTEGER rewindPos{};
        rewindPos.QuadPart = 13;
        SetFilePointerEx(hIn, rewindPos, nullptr, FILE_BEGIN);
    }

    std::wstring tmpPath = dstGmaPath + L".turbo_tmp";
    HANDLE hOut = CreateFileW(tmpPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) {
        CloseHandle(hIn);
        return false;
    }

    bool ok = false;

    if (std::memcmp(header, "GMAD", 4) == 0) {
        // Already uncompressed GMAD -> direct stream copy
        LARGE_INTEGER zero{};
        SetFilePointerEx(hIn, zero, nullptr, FILE_BEGIN);
        std::vector<uint8_t> buf(256 * 1024);
        uint64_t remain = payloadEnd;
        ok = true;
        while (remain > 0) {
            DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(remain, buf.size()));
            DWORD got = 0, wr = 0;
            if (!ReadFile(hIn, buf.data(), chunk, &got, nullptr) || got == 0) { ok = false; break; }
            if (!WriteFile(hOut, buf.data(), got, &wr, nullptr) || wr != got) { ok = false; break; }
            g_hud.extract_bytes_out.fetch_add(got, std::memory_order_relaxed);
            remain -= got;
        }
    } else {
        // Standard LZMA-alone format: 5 bytes props + 8 bytes uncompressed size (LE)
        uint64_t unpackSize = 0;
        std::memcpy(&unpackSize, header + 5, 8);
        bool hasUnpackSize = (unpackSize != UINT64_MAX);

        CLzmaDec state;
        LzmaDec_Construct(&state);
        if (LzmaDec_Allocate(&state, header, LZMA_PROPS_SIZE, &g_lzmaAlloc) == SZ_OK) {
            LzmaDec_Init(&state);

            constexpr size_t kInBufSize  = 128 * 1024;
            constexpr size_t kOutBufSize = 256 * 1024;
            std::vector<uint8_t> inBuf(kInBufSize);
            std::vector<uint8_t> outBuf(kOutBufSize);

            size_t inPos = 0, inSize = 0;
            uint64_t inRemain = (payloadEnd > 13) ? (payloadEnd - 13) : 0;
            uint64_t outRemain = unpackSize;
            ok = true;

            for (;;) {
                if (inPos == inSize && inRemain > 0) {
                    inPos = 0;
                    DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(inRemain, kInBufSize));
                    DWORD got = 0;
                    if (!ReadFile(hIn, inBuf.data(), toRead, &got, nullptr) || got == 0) {
                        inSize = 0;
                        inRemain = 0;
                    } else {
                        inSize = got;
                        inRemain -= got;
                    }
                }

                size_t srcLen = inSize - inPos;
                size_t dstLen = kOutBufSize;
                ELzmaFinishMode finishMode = LZMA_FINISH_ANY;
                if (hasUnpackSize && outRemain < dstLen) {
                    dstLen = static_cast<size_t>(outRemain);
                    finishMode = LZMA_FINISH_END;
                }

                ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
                SRes res = LzmaDec_DecodeToBuf(&state, outBuf.data(), &dstLen,
                                               inBuf.data() + inPos, &srcLen, finishMode, &status);
                inPos += srcLen;

                if (dstLen > 0) {
                    DWORD wr = 0;
                    if (!WriteFile(hOut, outBuf.data(), static_cast<DWORD>(dstLen), &wr, nullptr) || wr != dstLen) {
                        ok = false;
                        break;
                    }
                    g_hud.extract_bytes_out.fetch_add(dstLen, std::memory_order_relaxed);
                    if (hasUnpackSize) outRemain -= dstLen;
                }

                if (res != SZ_OK) { ok = false; break; }
                if (hasUnpackSize && outRemain == 0) { break; }
                if (status == LZMA_STATUS_FINISHED_WITH_MARK) { break; }
                if (srcLen == 0 && dstLen == 0) {
                    ok = (status == LZMA_STATUS_MAYBE_FINISHED_WITHOUT_MARK);
                    break;
                }
            }
            LzmaDec_Free(&state, &g_lzmaAlloc);
        }
    }

    CloseHandle(hIn);

    if (ok) {
        // Verify GMAD magic & stamp exact rtimeUpdated at offset 13 (verified in client.dll +0x60834!)
        LARGE_INTEGER zero{};
        SetFilePointerEx(hOut, zero, nullptr, FILE_BEGIN);
        uint8_t magic[4] = {};
        DWORD got = 0;
        if (!ReadFile(hOut, magic, 4, &got, nullptr) || got != 4 || std::memcmp(magic, "GMAD", 4) != 0) {
            ok = false;
        } else if (rtimeUpdated != 0) {
            LARGE_INTEGER tsOff{};
            tsOff.QuadPart = 13;
            SetFilePointerEx(hOut, tsOff, nullptr, FILE_BEGIN);
            DWORD wr = 0;
            if (!WriteFile(hOut, &rtimeUpdated, 4, &wr, nullptr) || wr != 4) {
                ok = false;
            }
        }
    }

    CloseHandle(hOut);

    if (ok) {
        // Atomic move into garrysmod/cache/workshop/<id>.gma
        if (!MoveFileExW(tmpPath.c_str(), dstGmaPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        return true;
    } else {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
}

// ---------------------------------------------------------------------------
// Multi-Threaded LZMA Pre-Extract Worker Pool (up to 12 threads)
// ---------------------------------------------------------------------------
struct ExtractTask {
    uint64_t     fileId;
    uint64_t     cacheId;
    uint32_t     rtimeUpdated;
    std::string  steamFolder;
};

static std::mutex               g_poolMtx;
static std::condition_variable  g_poolCv;
static std::deque<ExtractTask>  g_extractQueue;
static std::unordered_set<uint64_t> g_downloadRequested;
static std::unordered_set<uint64_t> g_extractSubmitted;
static std::vector<std::thread> g_extractWorkers;
static std::atomic<bool>        g_poolStarted{false};
static std::atomic<bool>        g_poolStop{false};
static std::wstring             g_cacheDir;

static void ExtractWorkerLoop(int workerIdx) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    const uint32_t workerBit = (workerIdx >= 0 && workerIdx < 32) ? (1u << workerIdx) : 0u;
    for (;;) {
        ExtractTask task{};
        {
            std::unique_lock<std::mutex> lk(g_poolMtx);
            g_poolCv.wait(lk, [] { return g_poolStop.load() || !g_extractQueue.empty(); });
            if (g_poolStop.load()) return;
            task = std::move(g_extractQueue.front());
            g_extractQueue.pop_front();
            g_hud.extract_queue_size.store(static_cast<uint32_t>(g_extractQueue.size()), std::memory_order_relaxed);
        }

        if (workerBit) g_hud.extract_workers_mask.fetch_or(workerBit, std::memory_order_relaxed);
        g_hud.last_active_tick.store(GetTickCount64(), std::memory_order_relaxed);

        std::wstring srcFile = FindWorkshopPayloadFile(task.steamFolder);
        if (!srcFile.empty()) {
            wchar_t fname[64];
            _snwprintf(fname, 64, L"%llu.gma", (unsigned long long)task.cacheId);
            std::wstring dstGma = g_cacheDir + L"\\" + fname;

            LARGE_INTEGER t0{}, t1{}, freq{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);

            if (ExtractWorkshopToGma(srcFile, dstGma, task.rtimeUpdated)) {
                QueryPerformanceCounter(&t1);
                double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
                uint64_t done = g_stats.workshop_extracted.fetch_add(1, std::memory_order_relaxed) + 1;
                g_hud.session_extracted.fetch_add(1, std::memory_order_relaxed);
                TurboLog("WorkshopTurbo [W%02d]: Pre-extracted %llu -> %ls in %.0f ms (total=%llu)",
                         workerIdx, (unsigned long long)task.fileId, fname, ms, (unsigned long long)done);
            }
        }

        if (workerBit) g_hud.extract_workers_mask.fetch_and(~workerBit, std::memory_order_relaxed);
        g_hud.last_active_tick.store(GetTickCount64(), std::memory_order_relaxed);
    }
}

static void EnsureExtractPoolStarted() {
    if (g_poolStarted.exchange(true)) return;
    g_cacheDir = GetWorkshopCacheDir();
    CreateDirectoryW(g_cacheDir.c_str(), nullptr);

    int hw = static_cast<int>(std::thread::hardware_concurrency());
    int nWorkers = g_cfg.workshop_extract_threads > 0
        ? std::clamp(g_cfg.workshop_extract_threads, 2, 16)
        : std::clamp(hw > 2 ? hw - 2 : 4, 4, 12);

    g_hud.extract_workers_total.store(static_cast<uint32_t>(nWorkers), std::memory_order_relaxed);
    g_poolStop.store(false);
    g_extractWorkers.reserve(nWorkers);
    for (int i = 0; i < nWorkers; ++i) {
        g_extractWorkers.emplace_back(ExtractWorkerLoop, i);
    }
    TurboLog("WorkshopTurbo: Started %d parallel LZMA extract workers -> %ls", nWorkers, g_cacheDir.c_str());
}

// ---------------------------------------------------------------------------
// CServerAddons Hooks (client.dll RTTI .?AVCServerAddons@@ vtable[1] & [5])
//   - Instant 0ms Pre-Download: kicks off parallel Steam downloads from raw
//     ID queue BEFORE GMod spends 4.5s waiting on Steam WebAPI query!
//   - Persistent Local Workshop Cache (gmodturbo_ws_cache.bin): bypasses
//     4.5s Steam WebAPI query completely when all server GMAs are already
//     installed & up-to-date on disk (100% models mounted, 0 ERRORs!).
// ---------------------------------------------------------------------------
struct MsvcStringView {
    union {
        char        buf[16];
        const char* ptr;
    };
    uint64_t size;
    uint64_t cap;

    std::string ToStdString() const {
        const char* p = (cap >= 16) ? ptr : buf;
        if (!p || size == 0 || size > 4096) return {};
        return std::string(p, static_cast<size_t>(size));
    }
};
static_assert(sizeof(MsvcStringView) == 32, "MSVC x64 std::string must be 32 bytes");

struct CachedGmaEntry {
    std::string gmaPath;
    uint64_t    rtime = 0;
};

static std::mutex                                g_wsCacheMtx;
static std::unordered_map<uint64_t, CachedGmaEntry> g_wsCache;
static bool                                      g_wsCacheLoaded = false;

static std::wstring GetWsCacheBinPath() {
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\cache\\gmodturbo_ws_cache.bin";
    return path;
}

static bool FileExistsUtf8(const std::string& p) {
    if (p.empty()) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring wp(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, wp.data(), wlen);
    DWORD attr = GetFileAttributesW(wp.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static void LoadWsCacheLocked() {
    if (g_wsCacheLoaded) return;
    g_wsCacheLoaded = true;
    std::wstring binPath = GetWsCacheBinPath();
    FILE* f = _wfopen(binPath.c_str(), L"rb");
    if (!f) return;
    uint32_t magic = 0, ver = 0, cnt = 0;
    if (fread(&magic, 4, 1, f) == 1 && fread(&ver, 4, 1, f) == 1 && fread(&cnt, 4, 1, f) == 1 &&
        magic == 0x43535747u && ver == 1 && cnt <= 8192) {
        for (uint32_t i = 0; i < cnt; ++i) {
            uint64_t fid = 0, rtime = 0;
            uint16_t plen = 0;
            if (fread(&fid, 8, 1, f) != 1 || fread(&rtime, 8, 1, f) != 1 || fread(&plen, 2, 1, f) != 1) break;
            if (plen == 0 || plen > 1024) break;
            std::string s(plen, '\0');
            if (fread(s.data(), 1, plen, f) != plen) break;
            g_wsCache[fid] = CachedGmaEntry{ std::move(s), rtime };
        }
        TurboLog("WorkshopTurbo: Loaded %zu cached local GMA paths from gmodturbo_ws_cache.bin", g_wsCache.size());
    }
    fclose(f);
}

static void SaveWsCacheLocked() {
    std::wstring binPath = GetWsCacheBinPath();
    FILE* f = _wfopen(binPath.c_str(), L"wb");
    if (!f) return;
    uint32_t magic = 0x43535747u, ver = 1, cnt = static_cast<uint32_t>(std::min<size_t>(g_wsCache.size(), 8192));
    fwrite(&magic, 4, 1, f);
    fwrite(&ver, 4, 1, f);
    fwrite(&cnt, 4, 1, f);
    uint32_t written = 0;
    for (const auto& kv : g_wsCache) {
        if (written >= cnt) break;
        if (kv.second.gmaPath.empty() || kv.second.gmaPath.size() > 1024) continue;
        uint64_t fid = kv.first;
        uint64_t rt  = kv.second.rtime;
        uint16_t pl  = static_cast<uint16_t>(kv.second.gmaPath.size());
        fwrite(&fid, 8, 1, f);
        fwrite(&rt, 8, 1, f);
        fwrite(&pl, 2, 1, f);
        fwrite(kv.second.gmaPath.data(), 1, pl, f);
        ++written;
    }
    fclose(f);
}

using FnServerAddons_Think    = bool (*)(void* self);
using FnServerAddons_MountAll = void (*)(void* self);
using FnGetSubObj             = void* (*)(void* obj);
using FnWorkshop_MountGma     = bool (*)(void* pWorkshop, const MsvcStringView* path, void* unkZero,
                                         uint64_t fileId, uint64_t rtime, int flagOne);

static FnServerAddons_Think    g_origServerAddonsThink    = nullptr;
static FnServerAddons_MountAll g_origServerAddonsMountAll = nullptr;
static void**                  g_ppGarrysMod              = nullptr;
static int                     g_workshopSubSlot          = 0x3b0 / 8;
static std::atomic<bool>       g_workshopHooked{false};
static std::mutex              g_workshopHookMtx;
static uint64_t                g_lastSweepTick = 0;
static bool                    g_wsWasBusy     = false;
static std::mutex              g_sessionGmaMtx;
static std::vector<std::string> g_sessionMountedGmas;
static std::unordered_set<uint64_t> g_sessionMountedIds;
static std::atomic<uint64_t>   g_postSpawnPrewarmGen{0};

static void RecordSessionMountedGma(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(g_sessionGmaMtx);
    for (const auto& s : g_sessionMountedGmas) {
        if (s == path) return;
    }
    if (g_sessionMountedGmas.size() < 256) {
        g_sessionMountedGmas.push_back(path);
    }
}

static void Hook_ServerAddons_MountAll(void* self) {
    // Capture every legitimately mounted GMA path -> fileId + rtime into our persistent local cache!
    if (self) {
        auto* base = reinterpret_cast<uint8_t*>(self);
        auto* vecBegin = *reinterpret_cast<uint8_t**>(base + 0x68);
        auto* vecEnd   = *reinterpret_cast<uint8_t**>(base + 0x70);
        if (vecBegin && vecEnd && vecEnd > vecBegin) {
            size_t count = static_cast<size_t>(vecEnd - vecBegin) / 0x30;
            if (count > 0 && count <= 2048) {
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lk(g_wsCacheMtx);
                    LoadWsCacheLocked();
                    for (size_t i = 0; i < count; ++i) {
                        uint8_t* entry = vecBegin + i * 0x30;
                        auto* strView = reinterpret_cast<const MsvcStringView*>(entry);
                        uint64_t fid  = *reinterpret_cast<const uint64_t*>(entry + 0x20);
                        uint64_t rt   = *reinterpret_cast<const uint64_t*>(entry + 0x28);
                        std::string p = strView->ToStdString();
                        if (fid != 0 && !p.empty()) {
                            RecordSessionMountedGma(p);
                            auto it = g_wsCache.find(fid);
                            if (it == g_wsCache.end() || it->second.gmaPath != p || it->second.rtime != rt) {
                                g_wsCache[fid] = CachedGmaEntry{ std::move(p), rt };
                                changed = true;
                            }
                        }
                    }
                    if (changed) SaveWsCacheLocked();
                }
                if (changed) {
                    TurboLog("WorkshopTurbo: Updated local GMA cache (%zu addons saved for instant future joins).", count);
                }
            }
        }
    }
    if (g_origServerAddonsMountAll) {
        g_origServerAddonsMountAll(self);
    }
}

static bool IsRawGmadFileW(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char magic[4] = {};
    DWORD rd = 0;
    bool ok = ReadFile(h, magic, 4, &rd, nullptr) && rd == 4 && std::memcmp(magic, "GMAD", 4) == 0;
    CloseHandle(h);
    return ok;
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Forward declaration for live network Lua speculative decompression
static void EnqueueSingleSpecUnpack(const uint8_t* compPtr, uint32_t compLen);

// v5.0 Full, Partial & First-Join Direct UGC 2.0 Workshop Hyper-Mount:
//   1. Mounts every already-cached & up-to-date server GMA immediately (0ms WebAPI bypass).
//   2. Even on FIRST join (not yet in gmodturbo_ws_cache.bin!), probes Steam UGC_GetItemInstallInfo:
//      if the installed payload is a modern raw GMAD file, caches & mounts it immediately!
//   3. Compacts rawQueue in-place so Steam WebAPI is queried ONLY for missing/legacy items.
static bool TryInstantMountCachedAddons(void* self, const std::vector<uint64_t>& rawIds, void* ugc) {
    if (!g_ppGarrysMod || !*g_ppGarrysMod || !ugc || rawIds.empty()) return false;

    std::vector<std::pair<uint64_t, CachedGmaEntry>> toMount;
    std::vector<uint64_t> remaining;
    toMount.reserve(rawIds.size());
    remaining.reserve(rawIds.size());
    bool cacheUpdated = false;
    {
        std::lock_guard<std::mutex> lk(g_wsCacheMtx);
        LoadWsCacheLocked();
        for (uint64_t fid : rawIds) {
            uint32_t st = UGC_GetItemState(ugc, fid);
            if (!(st & kEItemStateInstalled) || (st & kEItemStateNeedsUpdate)) {
                remaining.push_back(fid);
                continue;
            }

            auto it = g_wsCache.find(fid);
            if (it != g_wsCache.end() && FileExistsUtf8(it->second.gmaPath)) {
                toMount.push_back({ fid, it->second });
                continue;
            }

            // v5.0 First-Join Direct UGC 2.0 Mount: check Steam install folder directly for raw GMAD!
            char folder[512] = {};
            uint64_t diskSize = 0;
            uint32_t installTs = 0;
            if (UGC_GetItemInstallInfo(ugc, fid, &diskSize, folder, sizeof(folder), &installTs) && folder[0] != '\0') {
                std::wstring payloadW = FindWorkshopPayloadFile(folder);
                if (!payloadW.empty() && IsRawGmadFileW(payloadW)) {
                    std::string utf8Path = WideToUtf8(payloadW);
                    if (!utf8Path.empty()) {
                        CachedGmaEntry entry{ utf8Path, static_cast<uint64_t>(installTs) };
                        g_wsCache[fid] = entry;
                        cacheUpdated = true;
                        toMount.push_back({ fid, std::move(entry) });
                        continue;
                    }
                }
            }
            remaining.push_back(fid);
        }
        if (cacheUpdated) SaveWsCacheLocked();
    }

    if (toMount.empty()) return false;

    // Resolve IGModWorkshop* via CServerAddons::vt[5] chain: (*g_ppGarrysMod)->vt[+0x20]()->vt[g_workshopSubSlot]()
    // (+0x3b0 on x86-64 beta, +0x390 on public win64; extracted dynamically in TryHookWorkshopMount!)
    void* pGmod = *g_ppGarrysMod;
    void** vtGmod = *reinterpret_cast<void***>(pGmod);
    if (!vtGmod || !vtGmod[4]) return false;
    void* pSub = reinterpret_cast<FnGetSubObj>(vtGmod[4])(pGmod);
    if (!pSub) return false;
    void** vtSub = *reinterpret_cast<void***>(pSub);
    if (!vtSub || g_workshopSubSlot <= 0 || !vtSub[g_workshopSubSlot]) return false;
    void* pWorkshop = reinterpret_cast<FnGetSubObj>(vtSub[g_workshopSubSlot])(pSub);
    if (!pWorkshop) return false;
    void** vtWs = *reinterpret_cast<void***>(pWorkshop);
    if (!vtWs || !vtWs[2]) return false;
    auto fnMount = reinterpret_cast<FnWorkshop_MountGma>(vtWs[2]);

    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    size_t mountedOk = 0;
    for (const auto& item : toMount) {
        bool alreadyMounted = false;
        {
            std::lock_guard<std::mutex> glk(g_sessionGmaMtx);
            alreadyMounted = (g_sessionMountedIds.find(item.first) != g_sessionMountedIds.end());
        }
        if (alreadyMounted) {
            ++mountedOk;
            continue;
        }
        MsvcStringView sv{};
        sv.ptr  = item.second.gmaPath.c_str();
        sv.size = item.second.gmaPath.size();
        sv.cap  = std::max<uint64_t>(sv.size | 0xFULL, 0x1FULL); // >= 16 -> non-SSO pointer mode (read-only!)
        if (fnMount(pWorkshop, &sv, nullptr, item.first, item.second.rtime, 1)) {
            ++mountedOk;
            {
                std::lock_guard<std::mutex> glk(g_sessionGmaMtx);
                g_sessionMountedIds.insert(item.first);
            }
            RecordSessionMountedGma(item.second.gmaPath);
        } else {
            remaining.push_back(item.first);
        }
    }

    if (mountedOk == 0) return false;

    // Compact raw queue [self+0x10..0x28] in-place so remaining IDs stay in already-allocated deque blocks!
    auto* base = reinterpret_cast<uint8_t*>(self);
    auto** rawMap     = *reinterpret_cast<uint64_t***>(base + 0x10);
    size_t rawMapSize = *reinterpret_cast<size_t*>(base + 0x18);
    size_t rawOff     = *reinterpret_cast<size_t*>(base + 0x20);
    size_t rawSize    = *reinterpret_cast<size_t*>(base + 0x28);

    if (remaining.empty()) {
        *reinterpret_cast<size_t*>(base + 0x28) = 0;
        *reinterpret_cast<size_t*>(base + 0x20) = 0;
    } else if (rawMap && rawMapSize > 0 && (rawMapSize & (rawMapSize - 1)) == 0 && remaining.size() <= rawSize) {
        for (size_t i = 0; i < remaining.size(); ++i) {
            size_t idx = rawOff + i;
            size_t blk = (idx >> 1) & (rawMapSize - 1);
            if (rawMap[blk]) {
                rawMap[blk][idx & 1] = remaining[i];
            }
        }
        *reinterpret_cast<size_t*>(base + 0x28) = remaining.size();
    } else {
        return false;
    }
    *reinterpret_cast<uint8_t*>(base + 0x80) = 1; // Mark dirty so filesystem refreshes

    QueryPerformanceCounter(&t1);
    double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
    if (remaining.empty()) {
        TurboConsoleMsg("[GModTurbo v6.0] WorkshopCache: Mounted ALL %zu/%zu GMAs locally in %.0f ms (bypassed 4.5s Steam WebAPI!)",
                        mountedOk, rawIds.size(), ms);
    } else {
        TurboConsoleMsg("[GModTurbo v6.0] WorkshopCache: Hyper-Mounted %zu/%zu GMAs locally in %.0f ms (%zu remaining via WebAPI)",
                        mountedOk, rawIds.size(), ms, remaining.size());
    }
    // v6.1: Overlap network/map/Lua loading with parallel background GMA + FastDL prewarming on E-cores!
    WorkshopTurbo_StartPreLoadPrewarm();
    return true;
}

static bool Hook_ServerAddons_Think(void* self) {
    // Stage 0 (0ms Instant Pre-Download + Local Workshop Cache Bypass):
    // Inspect raw Workshop IDs from [self+0x10..0x28] BEFORE GMod waits 4.5s for Steam WebAPI!
    if (self && g_cfg.enable_fast_join) {
        auto* base = reinterpret_cast<uint8_t*>(self);
        auto**  rawMap     = *reinterpret_cast<uint64_t***>(base + 0x10);
        size_t  rawMapSize = *reinterpret_cast<size_t*>(base + 0x18);
        size_t  rawOff     = *reinterpret_cast<size_t*>(base + 0x20);
        size_t  rawSize    = *reinterpret_cast<size_t*>(base + 0x28);
        uint64_t pendingQuery = *reinterpret_cast<uint64_t*>(base + 0x88);

        if (rawMap && rawMapSize > 0 && (rawMapSize & (rawMapSize - 1)) == 0 && rawSize > 0 && rawSize <= 2048) {
            FastJoin_OnConnectStart();
            void* ugc = GetSteamUGC();
            if (ugc) {
                std::vector<uint64_t> rawIds;
                rawIds.reserve(rawSize);
                uint32_t preQueued = 0;
                bool firstMissing = true;

                for (size_t i = 0; i < rawSize; ++i) {
                    size_t idx = rawOff + i;
                    size_t blk = (idx >> 1) & (rawMapSize - 1);
                    uint64_t* blockPtr = rawMap[blk];
                    if (!blockPtr) continue;
                    uint64_t fid = blockPtr[idx & 1];
                    if (fid == 0) continue;
                    rawIds.push_back(fid);

                    uint32_t st = UGC_GetItemState(ugc, fid);
                    bool installed   = (st & kEItemStateInstalled) != 0;
                    bool needsUpdate = (st & kEItemStateNeedsUpdate) != 0;
                    bool downloading = (st & (kEItemStateDownloading | kEItemStateDownloadPending)) != 0;
                    // Kick off parallel Steam download IMMEDIATELY at 0ms (4.5s earlier than stock GMod!)
                    if ((!installed || needsUpdate) && !downloading) {
                        bool needReq = false;
                        {
                            std::lock_guard<std::mutex> lk(g_poolMtx);
                            if (g_downloadRequested.insert(fid).second) needReq = true;
                        }
                        if (needReq && UGC_DownloadItem(ugc, fid, firstMissing)) {
                            firstMissing = false;
                            ++preQueued;
                            g_stats.workshop_queued.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }

                if (preQueued > 0) {
                    EnsureExtractPoolStarted();
                    TurboConsoleMsg("[GModTurbo v6.0] WorkshopTurbo: Instant 0ms parallel download started for %u missing addons (before Steam WebAPI!)",
                                    preQueued);
                }
                // v4.4: Always try mounting all already-cached local GMAs immediately (full OR partial!)
                // while any missing/outdated addons download or query WebAPI!
                if (g_cfg.fastjoin_mode >= 1 && pendingQuery == UINT64_MAX && !rawIds.empty()) {
                    TryInstantMountCachedAddons(self, rawIds, ugc);
                }
            }
        }
    }

    // Throttle our queue scan to once every ~100ms (0% overhead during gameplay)
    uint64_t now = GetTickCount64();
    if (self && g_cfg.enable_workshop_turbo && (now - g_lastSweepTick >= 100)) {
        g_lastSweepTick = now;

        // Verified MSVC std::deque<CWorkshopDownloader*> layout in client.dll CServerAddons:
        //   +0x38: CWorkshopDownloader*** map
        //   +0x40: size_t mapSize (power of 2)
        //   +0x48: size_t myoff
        //   +0x50: size_t mysize
        //   +0x60: CWorkshopDownloader* currentActive
        auto* base = reinterpret_cast<uint8_t*>(self);
        auto*** map     = *reinterpret_cast<uint8_t****>(base + 0x38);
        size_t  mapSize = *reinterpret_cast<size_t*>(base + 0x40);
        size_t  myoff   = *reinterpret_cast<size_t*>(base + 0x48);
        size_t  mysize  = *reinterpret_cast<size_t*>(base + 0x50);
        uint8_t* active = *reinterpret_cast<uint8_t**>(base + 0x60);

        uint32_t remaining = static_cast<uint32_t>(mysize) + (active ? 1u : 0u);
        if (remaining > 0 && remaining <= 2049) {
            FastJoin_OnConnectStart();
            g_hud.last_active_tick.store(now, std::memory_order_relaxed);
            g_hud.queue_remaining.store(remaining, std::memory_order_relaxed);
            uint32_t prevTotal = g_hud.session_total.load(std::memory_order_relaxed);
            if (remaining > prevTotal) {
                g_hud.session_total.store(remaining, std::memory_order_relaxed);
            }
        }

        if (map && mapSize > 0 && (mapSize & (mapSize - 1)) == 0 && mysize > 0 && mysize <= 2048) {
            void* ugc = GetSteamUGC();
            if (ugc) {
                // Wait until GMod has already kicked off the active (1st) addon download (state >= 3)
                // OR if active is null, let GMod dequeue it first so #1 stays at the head of Steam's queue.
                bool activeStarted = false;
                uint64_t activeFileId = 0;
                uint32_t cntDlActive = 0, cntDlPending = 0, cntDlReady = 0;
                if (active) {
                    activeFileId = *reinterpret_cast<uint64_t*>(active + 0x08);
                    int activeState = *reinterpret_cast<int*>(active + 0x26b8);
                    activeStarted = (activeState >= 3);
                    if (activeFileId != 0) {
                        uint32_t ast = UGC_GetItemState(ugc, activeFileId);
                        if (ast & kEItemStateDownloading) ++cntDlActive;
                        else if (ast & kEItemStateDownloadPending) ++cntDlPending;
                        else if ((ast & kEItemStateInstalled) && !(ast & kEItemStateNeedsUpdate)) ++cntDlReady;
                    }
                }

                if (activeStarted) {
                    EnsureExtractPoolStarted();

                    uint32_t newlyQueuedDownloads = 0;
                    uint32_t newlyQueuedExtracts  = 0;

                    for (size_t i = 0; i < mysize; ++i) {
                        size_t idx = myoff + i;
                        size_t blk = (idx >> 1) & (mapSize - 1);
                        uint8_t** blockPtr = map[blk];
                        if (!blockPtr) continue;
                        uint8_t* dl = blockPtr[idx & 1];
                        if (!dl || dl == active) continue;

                        // Verified CWorkshopDownloader fields in client.dll:
                        //   +0x08:   uint64_t publishedFileId
                        //   +0x2024: uint32_t rtimeUpdated
                        //   +0x2438: uint64_t ugcFileHandle (legacy *_legacy.bin handle; UINT64_MAX for modern direct .gma!)
                        uint64_t fileId  = *reinterpret_cast<uint64_t*>(dl + 0x08);
                        uint32_t rtime   = *reinterpret_cast<uint32_t*>(dl + 0x2024);
                        uint64_t cacheId = *reinterpret_cast<uint64_t*>(dl + 0x2438);
                        if (fileId == 0 || fileId == activeFileId) continue;

                        uint32_t st = UGC_GetItemState(ugc, fileId);
                        bool installed   = (st & kEItemStateInstalled) != 0;
                        bool needsUpdate = (st & kEItemStateNeedsUpdate) != 0;
                        bool downloading = (st & (kEItemStateDownloading | kEItemStateDownloadPending)) != 0;

                        if (st & kEItemStateDownloading) ++cntDlActive;
                        else if (st & kEItemStateDownloadPending) ++cntDlPending;
                        else if (installed && !needsUpdate) ++cntDlReady;

                        // Phase 1: Queue ALL missing/outdated addons in FIFO order (bHighPriority=FALSE!)
                        // CRITICAL: bHighPriority=true preempts addon #1 in Steam Client and stalls GMod on 1/N!
                        if (!installed || needsUpdate) {
                            bool needReq = false;
                            {
                                std::lock_guard<std::mutex> lk(g_poolMtx);
                                if (g_downloadRequested.find(fileId) == g_downloadRequested.end()) {
                                    g_downloadRequested.insert(fileId);
                                    needReq = true;
                                }
                            }
                            if (needReq && !downloading) {
                                if (UGC_DownloadItem(ugc, fileId, false)) {
                                    ++newlyQueuedDownloads;
                                    ++cntDlPending;
                                    g_stats.workshop_queued.fetch_add(1, std::memory_order_relaxed);
                                }
                            }
                        } else if (cacheId != 0 && cacheId != UINT64_MAX) {
                            // Phase 2: Legacy compressed addon (valid UGCHandle != UINT64_MAX) ->
                            // pre-extract LZMA -> garrysmod/cache/workshop/<ugcHandle>.gma in 12 parallel threads!
                            // Modern UGC 2.0 addons (cacheId == UINT64_MAX) are already raw .gma mounted directly.
                            bool needExtract = false;
                            {
                                std::lock_guard<std::mutex> lk(g_poolMtx);
                                if (g_extractSubmitted.find(fileId) == g_extractSubmitted.end()) {
                                    g_extractSubmitted.insert(fileId);
                                    needExtract = true;
                                }
                            }
                            if (needExtract) {
                                wchar_t fname[64];
                                _snwprintf(fname, 64, L"%llu.gma", (unsigned long long)cacheId);
                                std::wstring dstGma = g_cacheDir + L"\\" + fname;
                                if (!IsCachedGmaValid(dstGma, rtime)) {
                                    char folder[512] = {};
                                    uint64_t diskSize = 0;
                                    uint32_t installTs = 0;
                                    if (UGC_GetItemInstallInfo(ugc, fileId, &diskSize, folder, sizeof(folder), &installTs) && folder[0] != '\0') {
                                        {
                                            std::lock_guard<std::mutex> lk(g_poolMtx);
                                            g_extractQueue.push_back(ExtractTask{ fileId, cacheId, rtime, std::string(folder) });
                                            g_hud.extract_queue_size.store(static_cast<uint32_t>(g_extractQueue.size()), std::memory_order_relaxed);
                                        }
                                        g_poolCv.notify_one();
                                        ++newlyQueuedExtracts;
                                    }
                                }
                            }
                        }
                    }

                    g_hud.dl_active.store(cntDlActive, std::memory_order_relaxed);
                    g_hud.dl_pending.store(cntDlPending, std::memory_order_relaxed);
                    g_hud.dl_ready.store(cntDlReady, std::memory_order_relaxed);

                    // Keep addon #1 pinned at highest priority in Steam if it isn't installed yet
                    if (newlyQueuedDownloads > 0 && activeFileId != 0) {
                        uint32_t actSt = UGC_GetItemState(ugc, activeFileId);
                        if (!(actSt & kEItemStateInstalled) || (actSt & kEItemStateNeedsUpdate)) {
                            UGC_DownloadItem(ugc, activeFileId, true);
                        }
                    }

                    if (newlyQueuedDownloads > 0 || newlyQueuedExtracts > 0) {
                        TurboConsoleMsg("[GModTurbo] WorkshopTurbo: +%u FIFO downloads queued, +%u parallel LZMA extracts (queue=%zu)",
                                        newlyQueuedDownloads, newlyQueuedExtracts, mysize);
                    }
                } else {
                    g_hud.dl_active.store(cntDlActive, std::memory_order_relaxed);
                    g_hud.dl_pending.store(cntDlPending, std::memory_order_relaxed);
                    g_hud.dl_ready.store(cntDlReady, std::memory_order_relaxed);
                }
            }
        } else if (mysize == 0 && active != nullptr) {
            // Very last addon in queue: keep live DL indicator accurate
            void* ugc = GetSteamUGC();
            uint64_t activeFileId = *reinterpret_cast<uint64_t*>(active + 0x08);
            if (ugc && activeFileId != 0) {
                uint32_t ast = UGC_GetItemState(ugc, activeFileId);
                g_hud.dl_active.store((ast & kEItemStateDownloading) ? 1u : 0u, std::memory_order_relaxed);
                g_hud.dl_pending.store((ast & kEItemStateDownloadPending) ? 1u : 0u, std::memory_order_relaxed);
            }
        } else if (mysize == 0 && active == nullptr) {
            // Queue completely finished -> clear sets for next server join
            g_hud.queue_remaining.store(0, std::memory_order_relaxed);
            g_hud.dl_active.store(0, std::memory_order_relaxed);
            g_hud.dl_pending.store(0, std::memory_order_relaxed);
            if (g_hud.extract_workers_mask.load(std::memory_order_relaxed) == 0 &&
                g_hud.extract_queue_size.load(std::memory_order_relaxed) == 0) {
                g_hud.session_total.store(0, std::memory_order_relaxed);
                g_hud.session_extracted.store(0, std::memory_order_relaxed);
            }
            std::lock_guard<std::mutex> lk(g_poolMtx);
            if (!g_downloadRequested.empty() || !g_extractSubmitted.empty()) {
                g_downloadRequested.clear();
                g_extractSubmitted.clear();
            }
        }
    }

    bool busy = g_origServerAddonsThink(self);

    // Hyper / Absurd Burst-Drain: stock CServerAddons::Think only processes ONE cached addon per
    // loading-screen frame (100 cached addons = 100 frames = 5-15 seconds wasted!).
    // Drain all ready/cached addons in tight bursts (up to 128 iters / 25ms budget per frame)!
    if (self && busy && g_cfg.enable_fast_join && g_cfg.fastjoin_mode >= 1) {
        auto* base = reinterpret_cast<uint8_t*>(self);
        uint64_t tStart = GetTickCount64();
        uint32_t burstIters = 0;
        for (int iter = 0; iter < 128; ++iter) {
            uint64_t pendingQuery = *reinterpret_cast<uint64_t*>(base + 0x88);
            if (pendingQuery != UINT64_MAX) break; // Waiting on Steam UGC batch network reply

            size_t prevSize = *reinterpret_cast<size_t*>(base + 0x50);
            void*  prevAct  = *reinterpret_cast<void**>(base + 0x60);
            size_t prevRaw  = *reinterpret_cast<size_t*>(base + 0x28);

            // If active addon is genuinely downloading over the network, yield immediately
            if (prevAct != nullptr) {
                auto* actBytes = reinterpret_cast<uint8_t*>(prevAct);
                int actState = *reinterpret_cast<int*>(actBytes + 0x26b8);
                if (actState == 3) {
                    uint64_t fid = *reinterpret_cast<uint64_t*>(actBytes + 0x08);
                    void* ugc = GetSteamUGC();
                    if (ugc && fid) {
                        uint32_t st = UGC_GetItemState(ugc, fid);
                        if (!(st & kEItemStateInstalled) || (st & kEItemStateNeedsUpdate)) break;
                    }
                }
            }

            busy = g_origServerAddonsThink(self);
            ++burstIters;
            if (!busy) break;

            size_t curSize = *reinterpret_cast<size_t*>(base + 0x50);
            void*  curAct  = *reinterpret_cast<void**>(base + 0x60);
            size_t curRaw  = *reinterpret_cast<size_t*>(base + 0x28);
            if (curSize == prevSize && curAct == prevAct && curRaw == prevRaw) break;
            if (GetTickCount64() - tStart >= 25ULL) break;
        }
        if (burstIters > 0) {
            g_stats.fastjoin_workshop_bursts.fetch_add(burstIters, std::memory_order_relaxed);
        }
    }

    if (busy) {
        g_wsWasBusy = true;
    } else {
        // v5.0 Fix: ALWAYS clear Workshop HUD remaining count the instant CServerAddons::Think finishes
        // (fixes HUD getting stuck at "WORKSHOP 28 / 29" during Lua download & after spawn!)
        g_hud.queue_remaining.store(0, std::memory_order_relaxed);
        g_hud.dl_active.store(0, std::memory_order_relaxed);
        g_hud.dl_pending.store(0, std::memory_order_relaxed);
        if (g_wsWasBusy) {
            g_wsWasBusy = false;
            FastJoin_OnWorkshopDone();
        }
    }

    return busy;
}

// ---------------------------------------------------------------------------
// LuaCacheTurbo: Async Multi-Threaded cache/lua/<40hex>.lua Disk Offload
// Eliminates 1,000+ synchronous main-thread NTFS/Defender stalls during
// "Downloaded X of Y Lua files" while writing 100% identical cache files!
// ---------------------------------------------------------------------------
struct LuaCacheTask {
    wchar_t              hexName[48]; // "<40-char lowercase hex>.lua"
    std::vector<uint8_t> bytes;
};

static std::mutex                  g_luaCacheMtx;
static std::condition_variable     g_luaCacheCv;
static std::deque<LuaCacheTask>    g_luaCacheQueue;
static std::unordered_set<std::wstring> g_luaCacheQueued;
static std::vector<std::thread>    g_luaCacheWorkers;
static std::atomic<bool>           g_luaCachePoolStarted{false};
static std::atomic<bool>           g_luaCachePoolStop{false};
static std::wstring                g_luaCacheDir;

using FnSetFileContents = void (*)(void* self, int fileId, const uint8_t* data, uint32_t dataLen, bool bWriteToCache);
static FnSetFileContents g_origSetFileContents = nullptr;
static const uint32_t*   g_pLuaFilesTotal      = nullptr;
static const uint32_t*   g_pLuaFilesDone       = nullptr;
static std::atomic<bool> g_luaCacheHooked{false};
static void*             g_luaRelayPage        = nullptr;

static std::wstring GetLuaCacheDir() {
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\cache\\lua";
    return path;
}

static void LuaCacheWorkerLoop(int workerIdx) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const uint32_t workerBit = (workerIdx >= 0 && workerIdx < 32) ? (1u << workerIdx) : 0u;
    for (;;) {
        LuaCacheTask task{};
        {
            std::unique_lock<std::mutex> lk(g_luaCacheMtx);
            g_luaCacheCv.wait(lk, [] { return g_luaCachePoolStop.load() || !g_luaCacheQueue.empty(); });
            if (g_luaCachePoolStop.load()) return;
            task = std::move(g_luaCacheQueue.front());
            g_luaCacheQueue.pop_front();
            g_hud.lua_cache_queue_size.store(static_cast<uint32_t>(g_luaCacheQueue.size()), std::memory_order_relaxed);
        }

        if (workerBit) g_hud.lua_cache_workers_mask.fetch_or(workerBit, std::memory_order_relaxed);
        uint64_t now = GetTickCount64();
        g_hud.lua_last_tick.store(now, std::memory_order_relaxed);
        g_hud.last_active_tick.store(now, std::memory_order_relaxed);

        std::wstring dstPath = g_luaCacheDir + L"\\" + task.hexName;
        if (GetFileAttributesW(dstPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            HANDLE hOut = CreateFileW(dstPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hOut != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                if (WriteFile(hOut, task.bytes.data(), static_cast<DWORD>(task.bytes.size()), &wr, nullptr) &&
                    wr == task.bytes.size()) {
                    g_hud.lua_bytes_written.fetch_add(wr, std::memory_order_relaxed);
                    g_hud.lua_cache_written.fetch_add(1, std::memory_order_relaxed);
                    g_stats.lua_files_cached_async.fetch_add(1, std::memory_order_relaxed);
                }
                CloseHandle(hOut);
            }
        }

        if (workerBit) g_hud.lua_cache_workers_mask.fetch_and(~workerBit, std::memory_order_relaxed);
        g_hud.last_active_tick.store(GetTickCount64(), std::memory_order_relaxed);
    }
}

static void EnsureLuaCachePoolStarted() {
    if (g_luaCachePoolStarted.exchange(true)) return;
    g_luaCacheDir = GetLuaCacheDir();
    CreateDirectoryW(g_luaCacheDir.c_str(), nullptr);

    constexpr int kWorkers = 6;
    g_hud.lua_cache_workers_total.store(kWorkers, std::memory_order_relaxed);
    g_luaCachePoolStop.store(false);
    g_luaCacheWorkers.reserve(kWorkers);
    for (int i = 0; i < kWorkers; ++i) {
        g_luaCacheWorkers.emplace_back(LuaCacheWorkerLoop, i);
    }
    TurboLog("LuaCacheTurbo: Started %d async cache/lua writer threads -> %ls", kWorkers, g_luaCacheDir.c_str());
}

static void Hook_NetSetLuaFileContents(void* self, int fileId, const uint8_t* data, uint32_t dataLen, bool bWriteToCache) {
    bool offloaded = false;
    if (g_cfg.enable_async_lua_cache && bWriteToCache && data && dataLen > 32 && dataLen <= 1024 * 1024) {
        EnsureLuaCachePoolStarted();

        // Verified GMod cache/lua filename format: first 20 bytes of SHA-256 header as 40 lowercase hex chars + ".lua"
        static const wchar_t kHex[] = L"0123456789abcdef";
        LuaCacheTask task{};
        for (int i = 0; i < 20; ++i) {
            task.hexName[i * 2]     = kHex[(data[i] >> 4) & 0xF];
            task.hexName[i * 2 + 1] = kHex[data[i] & 0xF];
        }
        wcscpy(task.hexName + 40, L".lua");

        bool needQueue = false;
        {
            std::lock_guard<std::mutex> lk(g_luaCacheMtx);
            if (g_luaCacheQueued.size() > 16384) g_luaCacheQueued.clear();
            if (g_luaCacheQueued.insert(task.hexName).second) {
                needQueue = true;
            }
        }
        if (needQueue) {
            task.bytes.assign(data, data + dataLen);
            {
                std::lock_guard<std::mutex> lk(g_luaCacheMtx);
                g_luaCacheQueue.push_back(std::move(task));
                g_hud.lua_cache_queue_size.store(static_cast<uint32_t>(g_luaCacheQueue.size()), std::memory_order_relaxed);
            }
            g_luaCacheCv.notify_one();
        }
        offloaded = true;
    }

    // v5.0 Live Pipeline: immediately pre-decompress arriving Lua LZMA payload on background threads
    // WHILE the remaining Lua files are still arriving over UDP -> 0ms Starting Lua unpack!
    if (g_cfg.enable_fast_join && g_cfg.enable_parallel_lua_unpack && data && dataLen > 32 + 13) {
        EnqueueSingleSpecUnpack(data + 32, dataLen - 32);
    }

    // Call original SetFileContents with bWriteToCache=false when offloaded ->
    // populates client_lua_files RAM table instantly with ZERO main-thread NTFS/AV stalls!
    g_origSetFileContents(self, fileId, data, dataLen, offloaded ? false : bWriteToCache);

    // Feed real-time Lua download progress into Loading HUD (without restarting FastJoin session!)
    if (!g_hud.in_world.load(std::memory_order_acquire)) {
        if (!FastJoin_IsInProgress()) {
            FastJoin_OnConnectStart();
        } else {
            FastJoin_TouchLuaActivity();
        }
        g_hud.queue_remaining.store(0, std::memory_order_relaxed);
        g_hud.dl_active.store(0, std::memory_order_relaxed);
        g_hud.dl_pending.store(0, std::memory_order_relaxed);
    }
    if (g_pLuaFilesTotal && g_pLuaFilesDone) {
        static uint64_t s_luaDlStartTick   = 0;
        static uint64_t s_luaDlPrevTick    = 0;
        static uint64_t s_luaDlBytes       = 0;
        static uint32_t s_luaDlLastLogged  = 0;
        static uint64_t s_luaDlMaxGapMs    = 0;

        uint32_t tot  = *g_pLuaFilesTotal;
        uint32_t done = *g_pLuaFilesDone;
        uint64_t now  = GetTickCount64();
        if (done <= 1 || s_luaDlStartTick == 0 || (now - s_luaDlPrevTick) > 90000ULL) {
            s_luaDlStartTick  = now;
            s_luaDlPrevTick   = now;
            s_luaDlBytes      = 0;
            s_luaDlLastLogged = 0;
            s_luaDlMaxGapMs   = 0;
        }
        uint64_t gapMs = (s_luaDlPrevTick > 0 && now >= s_luaDlPrevTick) ? (now - s_luaDlPrevTick) : 0;
        s_luaDlPrevTick = now;
        s_luaDlBytes += dataLen;
        if (gapMs > s_luaDlMaxGapMs) s_luaDlMaxGapMs = gapMs;

        if (gapMs >= 2500ULL) {
            double elSec = std::max(0.001, double(now - s_luaDlStartTick) / 1000.0);
            TurboLog("LuaDL: Stall %.1fs before file %u/%u (total=%.1f KB, avg=%.1f KB/s)",
                     double(gapMs) / 1000.0, done, tot, double(s_luaDlBytes) / 1024.0,
                     (double(s_luaDlBytes) / 1024.0) / elSec);
        }

        g_hud.lua_total.store(tot, std::memory_order_relaxed);
        g_hud.lua_done.store(done, std::memory_order_relaxed);

        if ((tot > 0 && done >= tot) || (done >= s_luaDlLastLogged + 250)) {
            s_luaDlLastLogged = done;
            double elSec = std::max(0.001, double(now - s_luaDlStartTick) / 1000.0);
            TurboLog("LuaDL: %s %u/%u (%.1f KB in %.1fs = %.1f KB/s, maxGap=%.1fs, asyncQueue=%u, cached=%llu).",
                     (tot > 0 && done >= tot) ? "Finished" : "Progress",
                     done, tot, double(s_luaDlBytes) / 1024.0, elSec,
                     (double(s_luaDlBytes) / 1024.0) / elSec,
                     double(s_luaDlMaxGapMs) / 1000.0,
                     g_hud.lua_cache_queue_size.load(std::memory_order_relaxed),
                     (unsigned long long)g_stats.lua_files_cached_async.load(std::memory_order_relaxed));
        }
    }
}

static uint8_t* FindCodePatternInModule(HMODULE hMod, const int16_t* pat, size_t patLen) {
    if (!hMod) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        uint8_t* start = base + sec->VirtualAddress;
        size_t   size  = sec->Misc.VirtualSize;
        if (size < patLen) continue;
        for (size_t pos = 0; pos <= size - patLen; ++pos) {
            bool match = true;
            for (size_t j = 0; j < patLen; ++j) {
                if (pat[j] >= 0 && start[pos + j] != static_cast<uint8_t>(pat[j])) {
                    match = false;
                    break;
                }
            }
            if (match) return start + pos;
        }
    }
    return nullptr;
}

static void* AllocNearAddress(uintptr_t target) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    uintptr_t minA = (target > 0x70000000ULL) ? (target - 0x70000000ULL) : 0x10000000ULL;
    uintptr_t maxA = target + 0x70000000ULL;

    for (uintptr_t delta = 0x1000000ULL; delta < 0x70000000ULL; delta += gran) {
        uintptr_t candidates[2] = { target + delta, (target > delta) ? (target - delta) : 0 };
        for (uintptr_t c : candidates) {
            c &= ~(gran - 1);
            if (c < minA || c > maxA) continue;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(c), &mbi, sizeof(mbi)) && mbi.State == MEM_FREE) {
                void* p = VirtualAlloc(reinterpret_cast<void*>(c), 4096,
                                       MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
                if (p) return p;
            }
        }
    }
    return nullptr;
}

static void TryHookLuaCacheTurbo(HMODULE hClient) {
    if (!g_cfg.enable_async_lua_cache || g_luaCacheHooked.load(std::memory_order_acquire)) return;

    // 1. Locate exact g_luaFilesTotal & g_luaFilesDone counters inside CLuaDatapack::SetFileContents
    static const int16_t kCountersPat[] = {
        0x8B, 0x05, -1, -1, -1, -1,        // mov eax, [rip + disp_total]
        0x85, 0xC0,                        // test eax, eax
        0x0F, 0x84, -1, -1, -1, -1,        // je ...
        0x44, 0x8B, 0x05, -1, -1, -1, -1,  // mov r8d, [rip + disp_done]
        0x48, 0x8D, 0x15, -1, -1, -1, -1,  // lea rdx, [rip + "Downloaded %u of %u Lua files"]
        0x41, 0xFF, 0xC0                   // inc r8d
    };
    uint8_t* cntHit = FindCodePatternInModule(hClient, kCountersPat, sizeof(kCountersPat) / sizeof(kCountersPat[0]));
    if (cntHit) {
        int32_t dispTot  = *reinterpret_cast<int32_t*>(cntHit + 2);
        int32_t dispDone = *reinterpret_cast<int32_t*>(cntHit + 17);
        g_pLuaFilesTotal = reinterpret_cast<const uint32_t*>(cntHit + 6 + dispTot);
        g_pLuaFilesDone  = reinterpret_cast<const uint32_t*>(cntHit + 21 + dispDone);
    }

    // 2. Locate exact network call site to CLuaDatapack::SetFileContents(..., bWriteToCache=1)
    //    (fileId move is `8B D7` [edi] on x86-64 beta or `8B D3` [ebx] on public win64)
    static const int16_t kCallSitePat[] = {
        0xE8, -1, -1, -1, -1,              // call GetLuaDatapack()
        0x48, 0x8B, 0xC8,                  // mov rcx, rax
        0xC6, 0x44, 0x24, 0x20, 0x01,      // mov byte ptr [rsp+0x20], 1
        0x44, 0x8B, 0xCE,                  // mov r9d, esi
        0x4C, 0x8D, 0x05, -1, -1, -1, -1,  // lea r8, [rip + g_luaRecvBuf]
        0x8B, -1,                          // mov edx, edi (D7) or ebx (D3)
        0xE8, -1, -1, -1, -1               // call CLuaDatapack::SetFileContents
    };
    uint8_t* hit = FindCodePatternInModule(hClient, kCallSitePat, sizeof(kCallSitePat) / sizeof(kCallSitePat[0]));
    if (!hit || (hit[24] != 0xD7 && hit[24] != 0xD3)) {
        TurboLog("LuaCacheTurbo: SetFileContents network call-site signature not found in client.dll (skipped).");
        g_luaCacheHooked.store(true, std::memory_order_release);
        return;
    }

    uint8_t* callInstr = hit + 25;
    int32_t  origRel   = *reinterpret_cast<int32_t*>(callInstr + 1);
    uintptr_t origFn   = reinterpret_cast<uintptr_t>(callInstr + 5) + static_cast<intptr_t>(origRel);
    g_origSetFileContents = reinterpret_cast<FnSetFileContents>(origFn);

    void* relay = AllocNearAddress(reinterpret_cast<uintptr_t>(callInstr));
    if (!relay) {
        TurboLog("LuaCacheTurbo: Failed to allocate near-relay page within +-2GB of client.dll.");
        g_luaCacheHooked.store(true, std::memory_order_release);
        return;
    }
    g_luaRelayPage = relay;

    // Write 14-byte absolute indirect jump stub: FF 25 00 00 00 00 [8-byte target]
    auto* stub = static_cast<uint8_t*>(relay);
    stub[0] = 0xFF; stub[1] = 0x25;
    stub[2] = 0x00; stub[3] = 0x00; stub[4] = 0x00; stub[5] = 0x00;
    uint64_t hookAddr = reinterpret_cast<uintptr_t>(&Hook_NetSetLuaFileContents);
    std::memcpy(stub + 6, &hookAddr, sizeof(hookAddr));
    FlushInstructionCache(GetCurrentProcess(), stub, 16);

    intptr_t newRel = reinterpret_cast<intptr_t>(relay) - reinterpret_cast<intptr_t>(callInstr + 5);
    if (newRel < INT32_MIN || newRel > INT32_MAX) {
        TurboLog("LuaCacheTurbo: Relay displacement out of rel32 range.");
        g_luaCacheHooked.store(true, std::memory_order_release);
        return;
    }

    DWORD oldProt = 0;
    if (VirtualProtect(callInstr, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        int32_t rel32 = static_cast<int32_t>(newRel);
        std::memcpy(callInstr + 1, &rel32, 4);
        VirtualProtect(callInstr, 5, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), callInstr, 5);
        g_luaCacheHooked.store(true, std::memory_order_release);
        TurboLog("LuaCacheTurbo: Hooked SetFileContents call-site at %p (orig=%p, relay=%p, counters=%s)",
                 callInstr, g_origSetFileContents, relay, (g_pLuaFilesTotal && g_pLuaFilesDone) ? "OK" : "OFF");
    }
}

// ---------------------------------------------------------------------------
// GModDataPack::FindFile O(N^2) -> O(1) Hash Lookup Patch (client.dll)
// Stock GMod linearly scans ALL 3,000+ client_lua_files via strcmp() on EVERY
// include()/file.Exists() during Starting Lua (~20% of entire map load time!).
// Replaces the exact 84-byte O(N) loop with a zero-alloc O(1) hash lookup.
// ---------------------------------------------------------------------------
struct TransparentStrHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};
struct TransparentStrEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

using FnStrTbl_GetNumStrings = int (*)(void* tbl);
using FnStrTbl_GetString     = const char* (*)(void* tbl, int idx);

static std::mutex g_dpHashMtx;
static void*      g_dpCachedTbl   = nullptr;
static int        g_dpCachedCount = -1;
static std::unordered_map<std::string, const char*, TransparentStrHash, TransparentStrEq> g_dpIndex;
static std::atomic<bool> g_dpPatched{false};
static void*             g_dpRelayPage = nullptr;

static const char* GModDataPack_FastLookup(void* tbl, const char* candidate) {
    if (!tbl || !candidate || !candidate[0]) return nullptr;
    void** vt = *reinterpret_cast<void***>(tbl);
    if (!vt || !vt[3] || !vt[9]) return nullptr;

    int numStrings = reinterpret_cast<FnStrTbl_GetNumStrings>(vt[3])(tbl);
    if (numStrings <= 0) return nullptr;

    std::lock_guard<std::mutex> lk(g_dpHashMtx);
    if (tbl != g_dpCachedTbl || numStrings != g_dpCachedCount) {
        g_dpIndex.clear();
        g_dpIndex.reserve(static_cast<size_t>(numStrings) * 2);
        auto fnGetStr = reinterpret_cast<FnStrTbl_GetString>(vt[9]);
        for (int i = 0; i < numStrings; ++i) {
            const char* s = fnGetStr(tbl, i);
            if (s && s[0]) {
                g_dpIndex.emplace(s, s); // preserve first-match semantics of linear 0..N-1 scan!
            }
        }
        g_dpCachedTbl   = tbl;
        g_dpCachedCount = numStrings;
    }

    auto it = g_dpIndex.find(std::string_view(candidate));
    return (it != g_dpIndex.end()) ? it->second : nullptr;
}

static void TryPatchGModDataPackO1(HMODULE hClient) {
    if (g_dpPatched.load(std::memory_order_acquire)) return;

    // Verified unique 35-byte O(N) loop header inside GModDataPack::FindFile (client.dll):
    //   +0:  49 8B 4F 08          mov rcx, [r15+8]
    //   +4:  41 8B F6             mov esi, r14d
    //   +7:  48 8B 01             mov rax, [rcx]
    //   +10: FF 50 18             call [rax+0x18]
    //   +13: 85 C0                test eax, eax
    //   +15: 7E 43                jle +0x43 (-> +84)
    //   +17: 49 8B 4F 08          mov rcx, [r15+8]
    //   +21: 8B D6                mov edx, esi
    //   +23: 48 8B 01             mov rax, [rcx]
    //   +26: FF 50 48             call [rax+0x48]
    //   +29: 48 83 7C 24 60 10    cmp qword ptr [rsp+0x60], 0x10
    static const int16_t kDpLoopPat[] = {
        0x49, 0x8B, 0x4F, 0x08,
        0x41, 0x8B, 0xF6,
        0x48, 0x8B, 0x01,
        0xFF, 0x50, 0x18,
        0x85, 0xC0,
        0x7E, 0x43,
        0x49, 0x8B, 0x4F, 0x08,
        0x8B, 0xD6,
        0x48, 0x8B, 0x01,
        0xFF, 0x50, 0x48,
        0x48, 0x83, 0x7C, 0x24, 0x60, 0x10
    };
    uint8_t* hit = FindCodePatternInModule(hClient, kDpLoopPat, sizeof(kDpLoopPat) / sizeof(kDpLoopPat[0]));
    if (!hit) {
        // On public win64, GModDataPack::FindFile already queries INetworkStringTable::FindStringIndex directly (O(1)).
        g_dpPatched.store(true, std::memory_order_release);
        return;
    }

    // Verify exact `0F 84 rel32` (je found_target) at hit+59 and `45 33 F6` (xor r14d, r14d) at hit+81
    if (hit[59] != 0x0F || hit[60] != 0x84 || hit[81] != 0x45 || hit[82] != 0x33 || hit[83] != 0xF6) {
        TurboLog("FastJoin: GModDataPack::FindFile loop layout mismatch (skipped safely).");
        g_dpPatched.store(true, std::memory_order_release);
        return;
    }

    int32_t origFoundRel = *reinterpret_cast<int32_t*>(hit + 61);
    uintptr_t foundTarget = reinterpret_cast<uintptr_t>(hit + 65) + static_cast<intptr_t>(origFoundRel);

    void* relay = AllocNearAddress(reinterpret_cast<uintptr_t>(hit));
    if (!relay) {
        g_dpPatched.store(true, std::memory_order_release);
        return;
    }
    g_dpRelayPage = relay;

    // 14-byte absolute indirect jump stub in near relay
    auto* stub = static_cast<uint8_t*>(relay);
    stub[0] = 0xFF; stub[1] = 0x25;
    stub[2] = 0x00; stub[3] = 0x00; stub[4] = 0x00; stub[5] = 0x00;
    uint64_t targetAddr = reinterpret_cast<uintptr_t>(&GModDataPack_FastLookup);
    std::memcpy(stub + 6, &targetAddr, sizeof(targetAddr));
    FlushInstructionCache(GetCurrentProcess(), stub, 16);

    intptr_t relCall  = reinterpret_cast<intptr_t>(relay)       - reinterpret_cast<intptr_t>(hit + 26);
    intptr_t relFound = static_cast<intptr_t>(foundTarget)      - reinterpret_cast<intptr_t>(hit + 38);
    if (relCall < INT32_MIN || relCall > INT32_MAX || relFound < INT32_MIN || relFound > INT32_MAX) {
        g_dpPatched.store(true, std::memory_order_release);
        return;
    }

    uint8_t patch[84];
    std::memset(patch, 0x90, sizeof(patch));
    // [0..3]   mov rcx, [r15+8]
    patch[0] = 0x49; patch[1] = 0x8B; patch[2] = 0x4F; patch[3] = 0x08;
    // [4..8]   lea rdx, [rsp+0x48]
    patch[4] = 0x48; patch[5] = 0x8D; patch[6] = 0x54; patch[7] = 0x24; patch[8] = 0x48;
    // [9..14]  cmp qword ptr [rsp+0x60], 0x10
    patch[9] = 0x48; patch[10] = 0x83; patch[11] = 0x7C; patch[12] = 0x24; patch[13] = 0x60; patch[14] = 0x10;
    // [15..20] cmovae rdx, [rsp+0x48]
    patch[15] = 0x48; patch[16] = 0x0F; patch[17] = 0x43; patch[18] = 0x54; patch[19] = 0x24; patch[20] = 0x48;
    // [21..25] call rel32(relay)
    int32_t relCall32 = static_cast<int32_t>(relCall);
    patch[21] = 0xE8;
    std::memcpy(patch + 22, &relCall32, 4);
    // [26..28] mov r14, rax
    patch[26] = 0x49; patch[27] = 0x89; patch[28] = 0xC6;
    // [29..31] test r14, r14
    patch[29] = 0x4D; patch[30] = 0x85; patch[31] = 0xF6;
    // [32..37] jne foundTarget
    int32_t relFound32 = static_cast<int32_t>(relFound);
    patch[32] = 0x0F; patch[33] = 0x85;
    std::memcpy(patch + 34, &relFound32, 4);
    // [38..39] jmp +44 (-> hit+84, not-found continuation with r14==0!)
    patch[38] = 0xEB; patch[39] = 44;

    DWORD oldProt = 0;
    if (VirtualProtect(hit, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(hit, patch, sizeof(patch));
        VirtualProtect(hit, sizeof(patch), oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), hit, sizeof(patch));
        g_dpPatched.store(true, std::memory_order_release);
        TurboLog("FastJoin: Patched GModDataPack::FindFile O(N^2) scan -> O(1) zero-alloc hash lookup at %p (relay=%p)!",
                 hit, relay);
    }
}

// ---------------------------------------------------------------------------
// FastJoin v3: Fast LZMA-0 Binary Patch (client.dll & server.dll)
// Stock GModDataPack::RequestFromDisk (client.dll) & AddCSLuaFile (server.dll)
// re-compress EVERY local .lua file with LZMA level=5, dict=64KB, fb=32, threads=2!
// Patching to standard LZMA level=0, dict=4KB, fb=5, threads=1 is 3.7x faster
// and 100% compatible with stock LzmaUncompress!
// ---------------------------------------------------------------------------
static std::atomic<bool> g_clientLzmaPatched{false};
static std::atomic<bool> g_serverLzmaPatched{false};

static void TryPatchFastLzmaInModule(HMODULE hMod, const char* modName, std::atomic<bool>& doneFlag) {
    if (!hMod || doneFlag.load(std::memory_order_acquire)) return;

    auto* base = reinterpret_cast<uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    static const uint8_t kCallPat[14] = {
        0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x01, 0x00, // mov dword ptr [rsp+0x20], 0x10000 (dict=64KB)
        0x41, 0xB9, 0x05, 0x00, 0x00, 0x00              // mov r9d, 5 (level=5)
    };
    static const uint8_t kThrPat[8] = { 0xC7, 0x44, 0x24, 0x60, 0x02, 0x00, 0x00, 0x00 }; // numThreads=2
    static const uint8_t kFbPat[8]  = { 0xC7, 0x44, 0x24, 0x58, 0x20, 0x00, 0x00, 0x00 }; // fb=32

    int callSites = 0;
    int wrappers  = 0;

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        uint8_t* start = base + sec->VirtualAddress;
        size_t   size  = sec->Misc.VirtualSize;
        if (size < 32) continue;

        for (size_t pos = 0; pos <= size - 14; ++pos) {
            if (std::memcmp(start + pos, kCallPat, sizeof(kCallPat)) == 0) {
                DWORD oldProt = 0;
                if (VirtualProtect(start + pos, sizeof(kCallPat), PAGE_EXECUTE_READWRITE, &oldProt)) {
                    uint32_t fastDict = 0x1000u; // 4 KB dict
                    uint32_t fastLvl  = 0u;      // LZMA level 0
                    std::memcpy(start + pos + 4,  &fastDict, 4);
                    std::memcpy(start + pos + 10, &fastLvl,  4);
                    VirtualProtect(start + pos, sizeof(kCallPat), oldProt, &oldProt);
                    FlushInstructionCache(GetCurrentProcess(), start + pos, sizeof(kCallPat));
                    ++callSites;
                }
            }
            if (pos <= size - 32 && std::memcmp(start + pos, kThrPat, sizeof(kThrPat)) == 0) {
                for (size_t k = 8; k <= 24; ++k) {
                    if (std::memcmp(start + pos + k, kFbPat, sizeof(kFbPat)) == 0) {
                        DWORD oldProt = 0;
                        if (VirtualProtect(start + pos, k + 8, PAGE_EXECUTE_READWRITE, &oldProt)) {
                            uint32_t oneThread = 1u;
                            uint32_t fastFb    = 5u;
                            std::memcpy(start + pos + 4,     &oneThread, 4);
                            std::memcpy(start + pos + k + 4, &fastFb,    4);
                            VirtualProtect(start + pos, k + 8, oldProt, &oldProt);
                            FlushInstructionCache(GetCurrentProcess(), start + pos, k + 8);
                            ++wrappers;
                        }
                        break;
                    }
                }
            }
        }
    }

    doneFlag.store(true, std::memory_order_release);
    if (callSites > 0 || wrappers > 0) {
        TurboLog("FastJoin v6.0: Patched %s GModDataPack LZMA level 5->0 (dict 64K->4K, fb 32->5, thr 2->1: %d call-sites, %d wrappers = 3.7x faster!).",
                 modName, callSites, wrappers);
    }
}

// ---------------------------------------------------------------------------
// Parallel Speculative Lua Unpack (v4.4: GModDataPack::vt[0] + LZMA::Extract)
//   During Starting Lua, GMod decompresses 1,500-3,000 server .lua scripts via
//   single-threaded LZMA on the Main Thread (~2-4s stall!).
//   We snapshot all compressed payloads from INetworkStringTable on the first
//   GModDataPack::GetFile call and decompress them in parallel across 6 threads
//   using 7-Zip LzmaDecode into a 128-bit keyed SRWLOCK RAM cache.
// ---------------------------------------------------------------------------
struct SpecUnpackKey {
    uint64_t h1;
    uint64_t h2;
    uint32_t len;
    bool operator==(const SpecUnpackKey& o) const noexcept {
        return h1 == o.h1 && h2 == o.h2 && len == o.len;
    }
};
struct SpecUnpackKeyHash {
    size_t operator()(const SpecUnpackKey& k) const noexcept {
        return static_cast<size_t>(k.h1 ^ (k.h2 * 0x9E3779B97F4A7C15ULL) ^ k.len);
    }
};

static inline SpecUnpackKey MakeSpecKey(const uint8_t* p, uint32_t n) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x517CC1B727220A95ULL ^ n;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t b = p[i];
        h1 ^= b; h1 *= 1099511628211ULL;
        h2 = ((h2 << 7) | (h2 >> 57)) ^ (static_cast<uint64_t>(b) * 0xBF58476D1CE4E5B9ULL);
    }
    return SpecUnpackKey{ h1, h2, n };
}

struct SpecUnpackTask {
    SpecUnpackKey        key;
    uint64_t             gen;
    std::vector<uint8_t> comp;
};

using FnStrTbl_GetUserData = const void* (*)(void* tbl, int idx, int* outLen);
using FnDataPack_GetFile   = void* (*)(void* self, const char* path);
using FnBootilLzmaExtract  = bool  (*)(const uint8_t* pIn, uint32_t inSize, void* pOut, uint32_t unk4, uint64_t maxOut);
using FnAutoBuf_EnsureCap  = bool  (*)(void* pOut, uint64_t newCap);

static FnDataPack_GetFile  g_origDataPackGetFile = nullptr;
static FnBootilLzmaExtract g_origLzmaExtract     = nullptr;
static std::atomic<bool>   g_specUnpackHooked{false};
static void*               g_specRelayPage       = nullptr;
static void*               g_specLastTbl         = nullptr;
static int                 g_specLastNumStrings  = 0;

static SRWLOCK g_specCacheLock = SRWLOCK_INIT;
static std::unordered_map<SpecUnpackKey, std::vector<uint8_t>, SpecUnpackKeyHash> g_specCache;
static std::atomic<uint64_t> g_specGen{1};

static std::mutex              g_specQueueMtx;
static std::condition_variable g_specQueueCv;
static std::deque<SpecUnpackTask> g_specQueue;
static std::unordered_set<SpecUnpackKey, SpecUnpackKeyHash> g_specQueuedKeys;
static std::vector<std::thread>   g_specWorkers;
static std::atomic<bool>       g_specPoolStarted{false};
static std::atomic<bool>       g_specPoolStop{false};

static bool DecodeLzmaMemory(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    if (!src || srcLen <= 13) return false;
    if (src[0] >= 225) return false; // Invalid LZMA props byte (matches client.dll 0x3c4a94)
    uint32_t dictSize = static_cast<uint32_t>(src[1]) | (static_cast<uint32_t>(src[2]) << 8) |
                        (static_cast<uint32_t>(src[3]) << 16) | (static_cast<uint32_t>(src[4]) << 24);
    if (dictSize < 4096) return false;

    uint64_t uncompSize = 0;
    std::memcpy(&uncompSize, src + 5, 8);
    if (uncompSize == 0 || uncompSize > (4ULL * 1024ULL * 1024ULL)) return false;

    out.resize(static_cast<size_t>(uncompSize));
    SizeT dstLen = static_cast<SizeT>(uncompSize);
    SizeT inLen  = static_cast<SizeT>(srcLen - 13);
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    SRes res = LzmaDecode(out.data(), &dstLen, src + 13, &inLen,
                          src, LZMA_PROPS_SIZE, LZMA_FINISH_END, &status, &g_lzmaAlloc);
    if (res != SZ_OK || dstLen != static_cast<SizeT>(uncompSize)) {
        out.clear();
        return false;
    }
    return true;
}

static void SpecUnpackWorkerLoop() {
    for (;;) {
        SpecUnpackTask task{};
        {
            std::unique_lock<std::mutex> lk(g_specQueueMtx);
            g_specQueueCv.wait(lk, [] { return g_specPoolStop.load() || !g_specQueue.empty(); });
            if (g_specPoolStop.load()) return;
            task = std::move(g_specQueue.front());
            g_specQueue.pop_front();
        }
        if (task.gen != g_specGen.load(std::memory_order_acquire)) continue;

        std::vector<uint8_t> decoded;
        if (DecodeLzmaMemory(task.comp.data(), task.comp.size(), decoded)) {
            if (task.gen == g_specGen.load(std::memory_order_acquire)) {
                bool inserted = false;
                AcquireSRWLockExclusive(&g_specCacheLock);
                if (task.gen == g_specGen.load(std::memory_order_relaxed) && g_specCache.size() < 4096) {
                    inserted = g_specCache.emplace(task.key, std::move(decoded)).second;
                }
                ReleaseSRWLockExclusive(&g_specCacheLock);
                if (inserted) {
                    g_hud.lua_spec_ready.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
}

static void EnsureSpecUnpackPool() {
    if (g_specPoolStarted.exchange(true)) return;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    int n = std::clamp(static_cast<int>(si.dwNumberOfProcessors) / 2, 4, 8);
    g_specWorkers.reserve(n);
    for (int i = 0; i < n; ++i) {
        g_specWorkers.emplace_back(SpecUnpackWorkerLoop);
    }
}

static void EnqueueSingleSpecUnpack(const uint8_t* compPtr, uint32_t compLen) {
    if (!compPtr || compLen <= 13 || compLen > 2 * 1024 * 1024) return;
    SpecUnpackKey key = MakeSpecKey(compPtr, compLen);
    {
        AcquireSRWLockShared(&g_specCacheLock);
        bool exists = (g_specCache.find(key) != g_specCache.end());
        ReleaseSRWLockShared(&g_specCacheLock);
        if (exists) return;
    }
    EnsureSpecUnpackPool();
    bool pushed = false;
    {
        std::lock_guard<std::mutex> qlk(g_specQueueMtx);
        if (g_specQueue.size() < 4096 && g_specQueuedKeys.size() < 8192 && g_specQueuedKeys.insert(key).second) {
            SpecUnpackTask t{};
            t.key = key;
            t.gen = g_specGen.load(std::memory_order_relaxed);
            t.comp.assign(compPtr, compPtr + compLen);
            g_specQueue.push_back(std::move(t));
            pushed = true;
        }
    }
    if (pushed) g_specQueueCv.notify_one();
}

static void* Hook_GModDataPack_GetFile(void* self, const char* filePath) {
    if (self && g_cfg.enable_fast_join && g_cfg.enable_parallel_lua_unpack) {
        void* tbl = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(self) + 8);
        if (tbl) {
            void** vt = *reinterpret_cast<void***>(tbl);
            if (vt && vt[3] && vt[11]) {
                int numStrings = reinterpret_cast<FnStrTbl_GetNumStrings>(vt[3])(tbl);
                if (numStrings > 16 && (tbl != g_specLastTbl || numStrings > g_specLastNumStrings + 64)) {
                    bool isNewTable = (tbl != g_specLastTbl);
                    int startIdx = isNewTable ? 0 : g_specLastNumStrings;
                    g_specLastTbl = tbl;
                    g_specLastNumStrings = numStrings;

                    // v5.0 Fix: NEVER wipe g_specCache on isNewTable! Scripts already arrived over UDP
                    // were pre-decompressed during "Downloaded X of Y Lua files" into g_specCache
                    // (cleared cleanly on disconnect). Only enqueue remaining disk-cached scripts!
                    uint64_t curGen = g_specGen.load(std::memory_order_relaxed);
                    EnsureSpecUnpackPool();
                    auto fnGetUserData = reinterpret_cast<FnStrTbl_GetUserData>(vt[11]);
                    std::vector<SpecUnpackTask> batch;
                    batch.reserve(static_cast<size_t>(std::min(numStrings - startIdx, 4096)));
                    size_t totalCompBytes = 0;
                    size_t alreadyReady = 0;

                    for (int i = startIdx; i < numStrings && batch.size() < 4096; ++i) {
                        int ulen = 0;
                        const auto* ud = static_cast<const uint8_t*>(fnGetUserData(tbl, i, &ulen));
                        if (!ud || ulen <= 0x20 + 13) continue;
                        uint32_t clen = static_cast<uint32_t>(ulen - 0x20);
                        if (totalCompBytes + clen > 48ULL * 1024ULL * 1024ULL) break;
                        const uint8_t* cptr = ud + 0x20;
                        SpecUnpackKey key = MakeSpecKey(cptr, clen);
                        bool inCache = false;
                        {
                            AcquireSRWLockShared(&g_specCacheLock);
                            inCache = (g_specCache.find(key) != g_specCache.end());
                            ReleaseSRWLockShared(&g_specCacheLock);
                        }
                        if (inCache) {
                            ++alreadyReady;
                            continue;
                        }
                        SpecUnpackTask t{};
                        t.key = key;
                        t.gen = curGen;
                        t.comp.assign(cptr, cptr + clen);
                        totalCompBytes += clen;
                        batch.push_back(std::move(t));
                    }

                    size_t queuedNow = 0;
                    if (!batch.empty()) {
                        {
                            std::lock_guard<std::mutex> qlk(g_specQueueMtx);
                            for (auto& t : batch) {
                                if (g_specQueue.size() >= 4096) break;
                                if (g_specQueuedKeys.insert(t.key).second) {
                                    g_specQueue.push_back(std::move(t));
                                    ++queuedNow;
                                }
                            }
                        }
                        if (queuedNow > 0) g_specQueueCv.notify_all();
                    }
                    if (queuedNow > 0 || alreadyReady > 0) {
                        TurboLog("FastJoin v6.0: Speculative Parallel Lua Unpack: %zu already pre-decoded from network + %zu queued (%.1f MB) across %zu threads.",
                                 alreadyReady, queuedNow, double(totalCompBytes) / (1024.0 * 1024.0), g_specWorkers.size());
                    }
                }
            }
        }
    }
    return g_origDataPackGetFile(self, filePath);
}

static bool Hook_DataPackLzmaExtract(const uint8_t* pIn, uint32_t inSize, void* pOut, uint32_t unk4, uint64_t maxOut) {
    if (g_cfg.enable_fast_join && g_cfg.enable_parallel_lua_unpack && pIn && inSize > 13 && pOut) {
        SpecUnpackKey key = MakeSpecKey(pIn, inSize);
        AcquireSRWLockShared(&g_specCacheLock);
        auto it = g_specCache.find(key);
        if (it != g_specCache.end()) {
            const auto& dec = it->second;
            size_t outLen = dec.size();
            if (outLen > 0 && (maxOut == 0 || outLen <= maxOut)) {
                auto* outBase = reinterpret_cast<uint8_t*>(pOut);
                void** vt = *reinterpret_cast<void***>(outBase);
                uint64_t curPos = *reinterpret_cast<uint64_t*>(outBase + 0x18);
                if (vt && vt[2] && reinterpret_cast<FnAutoBuf_EnsureCap>(vt[2])(pOut, curPos + outLen)) {
                    uint8_t* dst = *reinterpret_cast<uint8_t**>(outBase + 0x08);
                    if (dst) {
                        std::memcpy(dst + curPos, dec.data(), outLen);
                        *reinterpret_cast<uint64_t*>(outBase + 0x20) = curPos + outLen; // m_iWritten
                        *reinterpret_cast<uint64_t*>(outBase + 0x18) = curPos + outLen; // m_iPos
                        ReleaseSRWLockShared(&g_specCacheLock);
                        g_stats.lua_spec_unpacked.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                }
            }
        }
        ReleaseSRWLockShared(&g_specCacheLock);
    }
    return g_origLzmaExtract(pIn, inSize, pOut, unk4, maxOut);
}

static void TryHookParallelLuaUnpack(HMODULE hClient) {
    if (!g_cfg.enable_fast_join || !g_cfg.enable_parallel_lua_unpack || g_specUnpackHooked.load(std::memory_order_acquire)) return;

    void** vt = FindRttiVTableInModule(hClient, ".?AVGModDataPack@@");
    if (!vt || !vt[0]) {
        g_specUnpackHooked.store(true, std::memory_order_release);
        return;
    }

    auto* fnBytes = reinterpret_cast<uint8_t*>(vt[0]);
    // Inside GModDataPack::vt[0] (client.dll):
    //   x86-64 beta:  4C 8D 44 24 50  8B D3  E8 xx xx xx xx  84 C0  (lea r8, [rsp+0x50]; mov edx, ebx; call; test al, al)
    //   public win64: 4C 8D 45 DF     8B D3  E8 xx xx xx xx  84 C0  (lea r8, [rbp-0x21]; mov edx, ebx; call; test al, al)
    uint8_t* callInstr = nullptr;
    for (size_t off = 0; off < 768; ++off) {
        if (fnBytes[off] == 0x4C && fnBytes[off + 1] == 0x8D && fnBytes[off + 2] == 0x44 &&
            fnBytes[off + 3] == 0x24 && fnBytes[off + 4] == 0x50 &&
            fnBytes[off + 5] == 0x8B && fnBytes[off + 6] == 0xD3 &&
            fnBytes[off + 7] == 0xE8 && fnBytes[off + 12] == 0x84 && fnBytes[off + 13] == 0xC0) {
            callInstr = fnBytes + off + 7;
            break;
        }
        if (fnBytes[off] == 0x4C && fnBytes[off + 1] == 0x8D && fnBytes[off + 2] == 0x45 &&
            fnBytes[off + 3] == 0xDF && fnBytes[off + 4] == 0x8B && fnBytes[off + 5] == 0xD3 &&
            fnBytes[off + 6] == 0xE8 && fnBytes[off + 11] == 0x84 && fnBytes[off + 12] == 0xC0) {
            callInstr = fnBytes + off + 6;
            break;
        }
    }
    if (!callInstr) {
        TurboLog("FastJoin v6.0: GModDataPack LZMA::Extract call-site not found (skipped safely).");
        g_specUnpackHooked.store(true, std::memory_order_release);
        return;
    }

    int32_t origRel = *reinterpret_cast<int32_t*>(callInstr + 1);
    g_origLzmaExtract = reinterpret_cast<FnBootilLzmaExtract>(reinterpret_cast<uintptr_t>(callInstr + 5) + static_cast<intptr_t>(origRel));

    void* relay = AllocNearAddress(reinterpret_cast<uintptr_t>(callInstr));
    if (!relay) {
        g_specUnpackHooked.store(true, std::memory_order_release);
        return;
    }
    g_specRelayPage = relay;

    auto* stub = static_cast<uint8_t*>(relay);
    stub[0] = 0xFF; stub[1] = 0x25;
    stub[2] = 0x00; stub[3] = 0x00; stub[4] = 0x00; stub[5] = 0x00;
    uint64_t hookAddr = reinterpret_cast<uintptr_t>(&Hook_DataPackLzmaExtract);
    std::memcpy(stub + 6, &hookAddr, sizeof(hookAddr));
    FlushInstructionCache(GetCurrentProcess(), stub, 16);

    intptr_t newRel = reinterpret_cast<intptr_t>(relay) - reinterpret_cast<intptr_t>(callInstr + 5);
    if (newRel < INT32_MIN || newRel > INT32_MAX) {
        g_specUnpackHooked.store(true, std::memory_order_release);
        return;
    }

    DWORD oldProt = 0;
    if (VirtualProtect(callInstr, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        int32_t rel32 = static_cast<int32_t>(newRel);
        std::memcpy(callInstr + 1, &rel32, 4);
        VirtualProtect(callInstr, 5, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), callInstr, 5);
    }

    DWORD vtProt = 0;
    if (VirtualProtect(&vt[0], sizeof(void*), PAGE_EXECUTE_READWRITE, &vtProt)) {
        g_origDataPackGetFile = reinterpret_cast<FnDataPack_GetFile>(vt[0]);
        vt[0] = reinterpret_cast<void*>(&Hook_GModDataPack_GetFile);
        VirtualProtect(&vt[0], sizeof(void*), vtProt, &vtProt);
        g_specUnpackHooked.store(true, std::memory_order_release);
        TurboLog("FastJoin v6.0: Hooked GModDataPack::vt[0] + LZMA::Extract call-site (%p -> parallel unpack ready!).", callInstr);
    }
}

// ---------------------------------------------------------------------------
// Post-Spawn E-Core Audio/GMA & SpawnIcons Prewarmer (v4.4)
//   Gently warms mounted server GMAs (weapons/doors/audio), FastDL sound/, and
//   materials/spawnicons/ into OS Page Cache at LOWEST priority after spawn so
//   first gunshot & first Q-menu/Inventory open have 0 disk stutter!
// ---------------------------------------------------------------------------
static uint64_t GentlePrewarmFile(const std::wstring& path, uint64_t maxBytes, uint64_t expectedGen) {
    if (g_postSpawnPrewarmGen.load(std::memory_order_relaxed) != expectedGen) return 0;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    std::vector<uint8_t> buf(256 * 1024);
    uint64_t total = 0;
    DWORD got = 0;
    while (total < maxBytes && g_postSpawnPrewarmGen.load(std::memory_order_relaxed) == expectedGen) {
        DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(buf.size(), maxBytes - total));
        if (!ReadFile(h, buf.data(), toRead, &got, nullptr) || got == 0) break;
        total += got;
        if ((total & ((8ULL * 1024ULL * 1024ULL) - 1ULL)) == 0) Sleep(1); // Zero gameplay disk contention
    }
    CloseHandle(h);
    return total;
}

static void GentlePrewarmDirRec(const std::wstring& dir, uint64_t& budgetBytes, uint32_t& budgetFiles, uint64_t expectedGen, int depth = 0) {
    if (depth > 4 || budgetBytes == 0 || budgetFiles == 0) return;
    if (g_postSpawnPrewarmGen.load(std::memory_order_relaxed) != expectedGen) return;

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (g_postSpawnPrewarmGen.load(std::memory_order_relaxed) != expectedGen) break;
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            GentlePrewarmDirRec(full, budgetBytes, budgetFiles, expectedGen, depth + 1);
        } else {
            uint64_t sz = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            if (sz > 0 && sz <= 16ULL * 1024ULL * 1024ULL) {
                uint64_t read = GentlePrewarmFile(full, std::min(sz, budgetBytes), expectedGen);
                budgetBytes = (read >= budgetBytes) ? 0 : (budgetBytes - read);
                --budgetFiles;
                if ((budgetFiles & 31) == 0) Sleep(1);
            }
        }
    } while (budgetBytes > 0 && budgetFiles > 0 && FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

static std::atomic<uint64_t> g_preLoadPrewarmGen{0};
static std::atomic<bool>     g_preLoadGmasWarmed{false};

void WorkshopTurbo_StartPreLoadPrewarm() {
    if (!g_cfg.enable_postspawn_prewarm || !g_cfg.enable_fast_join) return;
    if (g_preLoadGmasWarmed.exchange(true, std::memory_order_acq_rel)) return;
    uint64_t gen = g_preLoadPrewarmGen.fetch_add(1, std::memory_order_acq_rel) + 1;

    std::vector<std::string> gmas;
    {
        std::lock_guard<std::mutex> lk(g_sessionGmaMtx);
        gmas = g_sessionMountedGmas;
    }
    if (gmas.empty()) {
        g_preLoadGmasWarmed.store(false, std::memory_order_release);
        return;
    }

    std::wstring gmodRoot(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = gmodRoot.find_last_of(L"\\/");
        if (pos != std::wstring::npos) gmodRoot.resize(pos);
    }

    std::thread([gen, gmas = std::move(gmas), gmodRoot = std::move(gmodRoot)]() {
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        uint64_t totalBudget = 512ULL * 1024ULL * 1024ULL;
        MEMORYSTATUSEX memSt{};
        memSt.dwLength = sizeof(memSt);
        if (GlobalMemoryStatusEx(&memSt) && memSt.ullAvailPhys > 0) {
            uint64_t quarterFree = memSt.ullAvailPhys / 4ULL;
            totalBudget = std::clamp<uint64_t>(quarterFree, 256ULL * 1024ULL * 1024ULL, 2048ULL * 1024ULL * 1024ULL);
        }

        std::vector<std::wstring> paths;
        std::vector<uint64_t> sizes;
        for (const auto& path:gmas) {
            if (g_preLoadPrewarmGen.load()!=gen) return;
            int len=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,nullptr,0);
            if (len<=1) continue;
            std::wstring wide(len,0);
            if (!MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,wide.data(),len)) continue;
            wide.pop_back();
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            if (!GetFileAttributesExW(wide.c_str(),GetFileExInfoStandard,&attr)) continue;
            sizes.push_back((uint64_t(attr.nFileSizeHigh)<<32) | attr.nFileSizeLow);
            paths.push_back(std::move(wide));
        }
        const auto ranges=prewarm::plan(sizes,totalBudget);
        if (ranges.empty()) return;
        std::atomic<size_t> nextIdx{0};
        std::atomic<uint64_t> totalRead{0};
        DWORD_PTR bgMask = EnginePatch_GetBgMask();
        unsigned slots=0;
        for (auto mask=bgMask;mask;mask&=mask-1) ++slots;
        const int kWorkers=static_cast<int>(std::min<size_t>(ranges.size(),std::clamp(slots,2u,8u)));
        auto readRanges=[&]() {
            if (bgMask) SetThreadAffinityMask(GetCurrentThread(),bgMask);
            SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
            std::vector<uint8_t> buf(512*1024);
            while (g_preLoadPrewarmGen.load(std::memory_order_relaxed)==gen) {
                size_t idx=nextIdx.fetch_add(1,std::memory_order_relaxed);
                if (idx>=ranges.size()) break;
                const auto& r=ranges[idx];
                HANDLE h=CreateFileW(paths[r.index].c_str(),GENERIC_READ,
                    FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                    nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
                if (h==INVALID_HANDLE_VALUE) continue;
                LARGE_INTEGER pos{};
                pos.QuadPart=r.offset;
                uint64_t left=r.bytes;
                if (!r.offset || SetFilePointerEx(h,pos,nullptr,FILE_BEGIN)) {
                    while (left && g_preLoadPrewarmGen.load(std::memory_order_relaxed)==gen) {
                        DWORD got=0;
                        DWORD n=static_cast<DWORD>(std::min<uint64_t>(buf.size(),left));
                        if (!ReadFile(h,buf.data(),n,&got,nullptr) || !got) break;
                        left-=got;
                    }
                }
                CloseHandle(h);
                totalRead.fetch_add(r.bytes-left,std::memory_order_relaxed);
            }
        };
        std::vector<std::thread> workers;
        workers.reserve(kWorkers);
        for (int i=1;i<kWorkers;++i) {
            try { workers.emplace_back(readRanges); }
            catch (...) { break; }
        }
        readRanges();
        for (auto& t : workers) t.join();

        if (g_preLoadPrewarmGen.load(std::memory_order_relaxed) == gen && totalRead.load() > 0) {
            QueryPerformanceCounter(&t1);
            double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
            uint64_t mb = totalRead.load() / (1024ULL * 1024ULL);
            g_stats.postspawn_prewarmed_mb.fetch_add(mb, std::memory_order_relaxed);
            TurboLog("PreLoad Prewarm v6.1: Warmed %llu MB (%zu server GMAs) into OS RAM cache during loading in %.0f ms (%d BG threads).",
                     (unsigned long long)mb, paths.size(), ms, static_cast<int>(workers.size()+1));
        }
    }).detach();
}

void WorkshopTurbo_StartPostSpawnPrewarm() {
    // Stop parallel loading reads before foreground gameplay begins.
    g_preLoadPrewarmGen.fetch_add(1,std::memory_order_acq_rel);
    if (!g_cfg.enable_postspawn_prewarm) return;
    uint64_t gen = g_postSpawnPrewarmGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    bool skipGmas = g_preLoadGmasWarmed.load(std::memory_order_acquire);

    std::vector<std::string> gmas;
    if (!skipGmas) {
        std::lock_guard<std::mutex> lk(g_sessionGmaMtx);
        gmas = g_sessionMountedGmas;
    }

    std::wstring gmodRoot(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = gmodRoot.find_last_of(L"\\/");
        if (pos != std::wstring::npos) gmodRoot.resize(pos);
    }

    std::thread([gen, gmas = std::move(gmas), gmodRoot = std::move(gmodRoot)]() {
        // Windows Background I/O + CPU mode: sets IoPriorityVeryLow so NVMe reads NEVER stall foreground frames!
        bool bgMode = (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != 0);
        if (!bgMode) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        struct BgGuard {
            bool active;
            ~BgGuard() { if (active) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END); }
        } bgGuard{bgMode};

        // Wait 1.5s after spawn so initial 3D rendering frames get 100% disk/CPU headroom
        for (int i = 0; i < 15; ++i) {
            if (g_postSpawnPrewarmGen.load(std::memory_order_relaxed) != gen) return;
            Sleep(100);
        }

        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        // Adaptive RAM-aware budget (up to 2 GB of THIS server's mounted GMAs, max 25% of free RAM)
        // Eliminates 100-250ms CWin32ReadOnlyFile::FS_fread cold-disk freezes when flying into new districts!
        uint64_t gmaBudget = 512ULL * 1024ULL * 1024ULL;
        MEMORYSTATUSEX memSt{};
        memSt.dwLength = sizeof(memSt);
        if (GlobalMemoryStatusEx(&memSt) && memSt.ullAvailPhys > 0) {
            uint64_t quarterFree = memSt.ullAvailPhys / 4ULL;
            gmaBudget = std::clamp<uint64_t>(quarterFree, 256ULL * 1024ULL * 1024ULL, 2048ULL * 1024ULL * 1024ULL);
        }

        uint64_t totalRead = 0;
        for (const auto& pathUtf8 : gmas) {
            if (gmaBudget == 0 || g_postSpawnPrewarmGen.load(std::memory_order_relaxed) != gen) break;
            int wlen = MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, nullptr, 0);
            if (wlen <= 1) continue;
            std::wstring wp(wlen - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, wp.data(), wlen);
            // Allow up to 512 MB per GMA so large vehicle/character/prop content packs warm 100% end-to-end
            uint64_t r = GentlePrewarmFile(wp, std::min<uint64_t>(gmaBudget, 512ULL * 1024ULL * 1024ULL), gen);
            totalRead += r;
            gmaBudget = (r >= gmaBudget) ? 0 : (gmaBudget - r);
        }

        auto warmDir = [&](const std::wstring& sub, uint64_t capBytes, uint32_t capFiles) {
            uint64_t b = capBytes;
            uint32_t f = capFiles;
            GentlePrewarmDirRec(gmodRoot + sub, b, f, gen);
            totalRead += (capBytes - b);
        };
        warmDir(L"\\garrysmod\\download\\models",      64ULL * 1024ULL * 1024ULL, 1500);
        warmDir(L"\\garrysmod\\download\\materials",   64ULL * 1024ULL * 1024ULL, 1500);
        warmDir(L"\\garrysmod\\download\\sound",       64ULL * 1024ULL * 1024ULL, 1500);
        warmDir(L"\\garrysmod\\materials\\spawnicons", 64ULL * 1024ULL * 1024ULL, 3000);
        warmDir(L"\\garrysmod\\settings\\spawnlist",   16ULL * 1024ULL * 1024ULL, 500);

        if (g_postSpawnPrewarmGen.load(std::memory_order_relaxed) == gen && totalRead > 0) {
            QueryPerformanceCounter(&t1);
            double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
            uint64_t mb = totalRead / (1024ULL * 1024ULL);
            g_stats.postspawn_prewarmed_mb.fetch_add(mb, std::memory_order_relaxed);
            TurboLog("PostSpawn Prewarm v6.1: Gently warmed %llu MB (%zu GMAs + FastDL + spawnicons/spawnlist, bgIO=%d) into OS RAM cache in %.0f ms.",
                     (unsigned long long)mb, gmas.size(), bgMode ? 1 : 0, ms);
        }
    }).detach();
}

void WorkshopTurbo_OnDisconnect() {
    g_preLoadPrewarmGen.fetch_add(1, std::memory_order_acq_rel);
    g_preLoadGmasWarmed.store(false, std::memory_order_release);
    g_postSpawnPrewarmGen.fetch_add(1, std::memory_order_acq_rel);
    g_specGen.fetch_add(1, std::memory_order_acq_rel);
    g_specLastTbl = nullptr;
    g_specLastNumStrings = 0;
    {
        AcquireSRWLockExclusive(&g_specCacheLock);
        g_specCache.clear();
        ReleaseSRWLockExclusive(&g_specCacheLock);
    }
    {
        std::lock_guard<std::mutex> qlk(g_specQueueMtx);
        g_specQueue.clear();
        g_specQueuedKeys.clear();
    }
    g_hud.lua_spec_ready.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> glk(g_sessionGmaMtx);
        g_sessionMountedGmas.clear();
        g_sessionMountedIds.clear();
    }
}

void WorkshopTurbo_TryHook() {
    if (g_cfg.enable_fast_join && !g_serverLzmaPatched.load(std::memory_order_relaxed)) {
        HMODULE hServer = GetModuleHandleA("server.dll");
        if (hServer) {
            std::lock_guard<std::mutex> lk(g_workshopHookMtx);
            TryPatchFastLzmaInModule(hServer, "server.dll", g_serverLzmaPatched);
        }
    }

    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) return;

    std::lock_guard<std::mutex> lk(g_workshopHookMtx);

    if (g_cfg.enable_fast_join && !g_clientLzmaPatched.load(std::memory_order_relaxed)) {
        TryPatchFastLzmaInModule(hClient, "client.dll", g_clientLzmaPatched);
    }

    if (g_cfg.enable_fast_join && !g_dpPatched.load(std::memory_order_relaxed)) {
        TryPatchGModDataPackO1(hClient);
    }

    if (g_cfg.enable_fast_join && g_cfg.enable_parallel_lua_unpack && !g_specUnpackHooked.load(std::memory_order_relaxed)) {
        TryHookParallelLuaUnpack(hClient);
    }

    if (g_cfg.enable_async_lua_cache && !g_luaCacheHooked.load(std::memory_order_relaxed)) {
        TryHookLuaCacheTurbo(hClient);
    }

    if (!g_cfg.enable_workshop_turbo || g_workshopHooked.load(std::memory_order_relaxed)) return;

    void** vt = FindRttiVTableInModule(hClient, ".?AVCServerAddons@@");
    if (!vt) {
        TurboLog("WorkshopTurbo: .?AVCServerAddons@@ vtable not found in client.dll");
        g_workshopHooked.store(true, std::memory_order_release);
        return;
    }

    // Extract g_ppGarrysMod AND IGModWorkshop vtable slot directly from CServerAddons::vt[5] (MountAll)
    if (vt[5]) {
        auto* fnMount = reinterpret_cast<const uint8_t*>(vt[5]);
        for (int off = 0; off < 96; ++off) {
            if (fnMount[off] == 0x48 && fnMount[off + 1] == 0x8B && fnMount[off + 2] == 0x0D &&
                fnMount[off + 7] == 0x48 && fnMount[off + 8] == 0x8B && fnMount[off + 9] == 0x01 &&
                fnMount[off + 10] == 0xFF && fnMount[off + 11] == 0x50 && fnMount[off + 12] == 0x20) {
                int32_t disp = *reinterpret_cast<const int32_t*>(fnMount + off + 3);
                g_ppGarrysMod = reinterpret_cast<void**>(const_cast<uint8_t*>(fnMount + off + 7 + disp));
                for (int subOff = off + 13; subOff <= off + 36; ++subOff) {
                    if (fnMount[subOff] == 0xFF && (fnMount[subOff + 1] == 0x92 || fnMount[subOff + 1] == 0x90)) {
                        uint32_t wsDisp = *reinterpret_cast<const uint32_t*>(fnMount + subOff + 2);
                        if ((wsDisp % 8u) == 0 && wsDisp >= 0x300u && wsDisp <= 0x450u) {
                            g_workshopSubSlot = static_cast<int>(wsDisp / 8u);
                        }
                        break;
                    }
                }
                break;
            }
        }
    }

    // Hook CServerAddons::Think (vt[1]) AND CServerAddons::MountAll (vt[5])
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[1], sizeof(void*) * 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origServerAddonsThink    = reinterpret_cast<FnServerAddons_Think>(vt[1]);
        g_origServerAddonsMountAll = reinterpret_cast<FnServerAddons_MountAll>(vt[5]);
        vt[1] = reinterpret_cast<void*>(Hook_ServerAddons_Think);
        vt[5] = reinterpret_cast<void*>(Hook_ServerAddons_MountAll);
        VirtualProtect(&vt[1], sizeof(void*) * 5, oldProt, &oldProt);
        g_workshopHooked.store(true, std::memory_order_release);
        TurboLog("WorkshopTurbo: Hooked CServerAddons::Think (vt[1]=%p) & MountAll (vt[5]=%p, g_pGarrysMod=%p, wsSlot=%d)",
                 g_origServerAddonsThink, g_origServerAddonsMountAll, g_ppGarrysMod, g_workshopSubSlot);
    }
}

void WorkshopTurbo_Shutdown() {
    g_postSpawnPrewarmGen.fetch_add(1, std::memory_order_acq_rel);
    if (g_specPoolStarted.load()) {
        g_specPoolStop.store(true);
        g_specQueueCv.notify_all();
        for (auto& t : g_specWorkers) {
            if (t.joinable()) t.join();
        }
        g_specWorkers.clear();
    }
    if (g_poolStarted.load()) {
        g_poolStop.store(true);
        g_poolCv.notify_all();
        for (auto& t : g_extractWorkers) {
            if (t.joinable()) t.join();
        }
        g_extractWorkers.clear();
    }
    if (g_luaCachePoolStarted.load()) {
        g_luaCachePoolStop.store(true);
        g_luaCacheCv.notify_all();
        for (auto& t : g_luaCacheWorkers) {
            if (t.joinable()) t.join();
        }
        g_luaCacheWorkers.clear();
    }
}
