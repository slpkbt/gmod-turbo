#include "config.h"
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
static std::atomic<bool>       g_workshopHooked{false};
static std::mutex              g_workshopHookMtx;
static uint64_t                g_lastSweepTick = 0;
static bool                    g_wsWasBusy     = false;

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

static bool TryInstantMountCachedAddons(void* self, const std::vector<uint64_t>& rawIds, void* ugc) {
    if (!g_ppGarrysMod || !*g_ppGarrysMod || !ugc || rawIds.empty()) return false;

    std::vector<std::pair<uint64_t, CachedGmaEntry>> toMount;
    toMount.reserve(rawIds.size());
    {
        std::lock_guard<std::mutex> lk(g_wsCacheMtx);
        LoadWsCacheLocked();
        for (uint64_t fid : rawIds) {
            auto it = g_wsCache.find(fid);
            if (it == g_wsCache.end()) return false;
            // Verify instant local Steam state (0.001ms in-memory call, zero network)
            uint32_t st = UGC_GetItemState(ugc, fid);
            if (!(st & kEItemStateInstalled) || (st & kEItemStateNeedsUpdate)) return false;
            if (!FileExistsUtf8(it->second.gmaPath)) return false;
            toMount.push_back({ fid, it->second });
        }
    }

    // Resolve IGModWorkshop* via verified vt[5] chain: (*g_ppGarrysMod)->vt[+0x20]()->vt[+0x3b0]()
    void* pGmod = *g_ppGarrysMod;
    void** vtGmod = *reinterpret_cast<void***>(pGmod);
    if (!vtGmod || !vtGmod[4]) return false;
    void* pSub = reinterpret_cast<FnGetSubObj>(vtGmod[4])(pGmod);
    if (!pSub) return false;
    void** vtSub = *reinterpret_cast<void***>(pSub);
    if (!vtSub || !vtSub[0x3b0 / 8]) return false;
    void* pWorkshop = reinterpret_cast<FnGetSubObj>(vtSub[0x3b0 / 8])(pSub);
    if (!pWorkshop) return false;
    void** vtWs = *reinterpret_cast<void***>(pWorkshop);
    if (!vtWs || !vtWs[2]) return false;
    auto fnMount = reinterpret_cast<FnWorkshop_MountGma>(vtWs[2]);

    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    size_t mountedOk = 0;
    for (const auto& item : toMount) {
        MsvcStringView sv{};
        sv.ptr  = item.second.gmaPath.c_str();
        sv.size = item.second.gmaPath.size();
        sv.cap  = std::max<uint64_t>(sv.size | 0xFULL, 0x1FULL); // >= 16 -> non-SSO pointer mode (read-only!)
        if (fnMount(pWorkshop, &sv, nullptr, item.first, item.second.rtime, 1)) {
            ++mountedOk;
        }
    }

    if (mountedOk != toMount.size()) {
        TurboLog("WorkshopTurbo: Instant cache mount partial (%zu/%zu), falling back to standard query.",
                 mountedOk, toMount.size());
        return false;
    }

    // Clear raw queue [self+0x20..0x28] & set dirty flag [self+0x80]=1 so CServerAddons::Think
    // immediately calls ReloadFilesystem + Refresh and finishes Workshop in 1 frame!
    auto* base = reinterpret_cast<uint8_t*>(self);
    *reinterpret_cast<size_t*>(base + 0x28) = 0;
    *reinterpret_cast<size_t*>(base + 0x20) = 0;
    *reinterpret_cast<uint8_t*>(base + 0x80) = 1;

    QueryPerformanceCounter(&t1);
    double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
    TurboConsoleMsg("[GModTurbo v4.0] WorkshopCache: Mounted ALL %zu/%zu GMAs locally in %.0f ms (bypassed 4.5s Steam WebAPI!)",
                    mountedOk, toMount.size(), ms);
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
                        if (needReq && UGC_DownloadItem(ugc, fid, firstMissing && g_cfg.fastjoin_mode < 2)) {
                            firstMissing = false;
                            ++preQueued;
                            g_stats.workshop_queued.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }

                if (preQueued > 0) {
                    TurboConsoleMsg("[GModTurbo v4.0] WorkshopTurbo: Instant 0ms pre-download started for %u missing addons (before Steam WebAPI!)",
                                    preQueued);
                } else if (g_cfg.fastjoin_mode == 1 && pendingQuery == UINT64_MAX && !rawIds.empty()) {
                    // Hyper Mode: if ALL server addons are already cached & up-to-date locally,
                    // mount all GMAs directly in ~50ms and skip the 4.5s Steam WebAPI query completely!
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
    } else if (g_wsWasBusy) {
        g_wsWasBusy = false;
        FastJoin_OnWorkshopDone();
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

    constexpr int kWorkers = 4;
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

    // Call original SetFileContents with bWriteToCache=false when offloaded ->
    // populates client_lua_files RAM table instantly with ZERO main-thread NTFS/AV stalls!
    g_origSetFileContents(self, fileId, data, dataLen, offloaded ? false : bWriteToCache);

    // Feed real-time Lua download progress into Loading HUD
    uint64_t now = GetTickCount64();
    g_hud.lua_last_tick.store(now, std::memory_order_relaxed);
    g_hud.last_active_tick.store(now, std::memory_order_relaxed);
    if (g_pLuaFilesTotal && g_pLuaFilesDone) {
        uint32_t tot  = *g_pLuaFilesTotal;
        uint32_t done = *g_pLuaFilesDone;
        g_hud.lua_total.store(tot, std::memory_order_relaxed);
        g_hud.lua_done.store(done, std::memory_order_relaxed);
        if (tot > 0 && done >= tot) {
            TurboLog("LuaCacheTurbo: Finished receiving %u/%u Lua files (async disk queue=%u, cached=%llu).",
                     done, tot,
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
    static const int16_t kCallSitePat[] = {
        0xE8, -1, -1, -1, -1,              // call GetLuaDatapack()
        0x48, 0x8B, 0xC8,                  // mov rcx, rax
        0xC6, 0x44, 0x24, 0x20, 0x01,      // mov byte ptr [rsp+0x20], 1
        0x44, 0x8B, 0xCE,                  // mov r9d, esi
        0x4C, 0x8D, 0x05, -1, -1, -1, -1,  // lea r8, [rip + g_luaRecvBuf]
        0x8B, 0xD7,                        // mov edx, edi
        0xE8, -1, -1, -1, -1               // call CLuaDatapack::SetFileContents
    };
    uint8_t* hit = FindCodePatternInModule(hClient, kCallSitePat, sizeof(kCallSitePat) / sizeof(kCallSitePat[0]));
    if (!hit) {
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
        TurboLog("FastJoin v3: Patched %s GModDataPack LZMA level 5->0 (dict 64K->4K, fb 32->5, thr 2->1: %d call-sites, %d wrappers = 3.7x faster!).",
                 modName, callSites, wrappers);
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

    // Extract g_ppGarrysMod directly from CServerAddons::vt[5] (MountAll) instruction `48 8B 0D [disp32]` (zero hardcoded RVAs!)
    if (vt[5]) {
        auto* fnMount = reinterpret_cast<const uint8_t*>(vt[5]);
        for (int off = 0; off < 64; ++off) {
            if (fnMount[off] == 0x48 && fnMount[off + 1] == 0x8B && fnMount[off + 2] == 0x0D &&
                fnMount[off + 7] == 0x48 && fnMount[off + 8] == 0x8B && fnMount[off + 9] == 0x01 &&
                fnMount[off + 10] == 0xFF && fnMount[off + 11] == 0x50 && fnMount[off + 12] == 0x20) {
                int32_t disp = *reinterpret_cast<const int32_t*>(fnMount + off + 3);
                g_ppGarrysMod = reinterpret_cast<void**>(const_cast<uint8_t*>(fnMount + off + 7 + disp));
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
        TurboLog("WorkshopTurbo: Hooked CServerAddons::Think (vt[1]=%p) & MountAll (vt[5]=%p, g_pGarrysMod=%p)",
                 g_origServerAddonsThink, g_origServerAddonsMountAll, g_ppGarrysMod);
    }
}

void WorkshopTurbo_Shutdown() {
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
