#include "config.h"
#include "../third_party/lzma/LzmaDec.h"

#include <vector>
#include <deque>
#include <unordered_set>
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
    for (;;) {
        ExtractTask task{};
        {
            std::unique_lock<std::mutex> lk(g_poolMtx);
            g_poolCv.wait(lk, [] { return g_poolStop.load() || !g_extractQueue.empty(); });
            if (g_poolStop.load()) return;
            task = std::move(g_extractQueue.front());
            g_extractQueue.pop_front();
        }

        std::wstring srcFile = FindWorkshopPayloadFile(task.steamFolder);
        if (srcFile.empty()) continue;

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
            TurboLog("WorkshopTurbo [W%02d]: Pre-extracted %llu -> %ls in %.0f ms (total=%llu)",
                     workerIdx, (unsigned long long)task.fileId, fname, ms, (unsigned long long)done);
        }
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

    g_poolStop.store(false);
    g_extractWorkers.reserve(nWorkers);
    for (int i = 0; i < nWorkers; ++i) {
        g_extractWorkers.emplace_back(ExtractWorkerLoop, i);
    }
    TurboLog("WorkshopTurbo: Started %d parallel LZMA extract workers -> %ls", nWorkers, g_cacheDir.c_str());
}

// ---------------------------------------------------------------------------
// CServerAddons::Think Hook (client.dll RTTI .?AVCServerAddons@@ vtable[1])
// ---------------------------------------------------------------------------
using FnServerAddons_Think = bool (*)(void* self);
static FnServerAddons_Think g_origServerAddonsThink = nullptr;
static std::atomic<bool>    g_workshopHooked{false};
static std::mutex           g_workshopHookMtx;
static uint64_t             g_lastSweepTick = 0;

static bool Hook_ServerAddons_Think(void* self) {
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

        if (map && mapSize > 0 && (mapSize & (mapSize - 1)) == 0 && mysize > 0 && mysize <= 2048) {
            void* ugc = GetSteamUGC();
            if (ugc) {
                // Wait until GMod has already kicked off the active (1st) addon download (state >= 3)
                // OR if active is null, let GMod dequeue it first so #1 stays at the head of Steam's queue.
                bool activeStarted = false;
                uint64_t activeFileId = 0;
                if (active) {
                    activeFileId = *reinterpret_cast<uint64_t*>(active + 0x08);
                    int activeState = *reinterpret_cast<int*>(active + 0x26b8);
                    activeStarted = (activeState >= 3);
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
                                        }
                                        g_poolCv.notify_one();
                                        ++newlyQueuedExtracts;
                                    }
                                }
                            }
                        }
                    }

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
                }
            }
        } else if (mysize == 0 && active == nullptr) {
            // Queue completely finished -> clear sets for next server join
            std::lock_guard<std::mutex> lk(g_poolMtx);
            if (!g_downloadRequested.empty() || !g_extractSubmitted.empty()) {
                g_downloadRequested.clear();
                g_extractSubmitted.clear();
            }
        }
    }

    return g_origServerAddonsThink(self);
}

void WorkshopTurbo_TryHook() {
    if (!g_cfg.enable_workshop_turbo || g_workshopHooked.load(std::memory_order_acquire)) return;

    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) return;

    std::lock_guard<std::mutex> lk(g_workshopHookMtx);
    if (g_workshopHooked.load(std::memory_order_relaxed)) return;

    void** vt = FindRttiVTableInModule(hClient, ".?AVCServerAddons@@");
    if (!vt) {
        TurboLog("WorkshopTurbo: .?AVCServerAddons@@ vtable not found in client.dll");
        g_workshopHooked.store(true, std::memory_order_release);
        return;
    }

    // Verified CServerAddons::Think is vtable[1]
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[1], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origServerAddonsThink = reinterpret_cast<FnServerAddons_Think>(vt[1]);
        vt[1] = reinterpret_cast<void*>(Hook_ServerAddons_Think);
        VirtualProtect(&vt[1], sizeof(void*), oldProt, &oldProt);
        g_workshopHooked.store(true, std::memory_order_release);
        TurboLog("WorkshopTurbo: Hooked CServerAddons::Think (vtable[1], orig=%p)", g_origServerAddonsThink);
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
}
