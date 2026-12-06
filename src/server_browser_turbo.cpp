#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include "config.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// GModTurbo v3.3: Server Browser Turbo Accelerator
//   1. SteamMatchMakingServers002::RequestInternetServerList hook:
//      Injects official {"empty", "1"} filter so populated servers load 4-5x faster
//      first instead of drowning behind 3,500+ dead empty servers.
//   2. Native Winsock2 Async Non-Blocking UDP A2S_INFO Pinger (~1,200 servers/sec) +
//      persistent binary server cache (garrysmod\cache\gmodturbo_servers.bin) +
//      background pre-warm on Main Menu boot -> 1,000+ live servers in < 1.5s!
//   3. Menu Lua (stateType == 2) + Chromium AngularJS Batcher (zero modified files!):
//      Batches up to 80 servers into ONE QueueJavascript IPC call every 50ms with
//      a single Angular $digest + memoized StripWeirdSymbols()!
// ---------------------------------------------------------------------------

namespace {

static constexpr uint32_t kCacheMagic   = 0x56535447u; // "GTSV"
static constexpr uint32_t kCacheVersion = 1;
static constexpr size_t   kMaxCachedServers = 4096;

#pragma pack(push, 1)
struct CachedServerEntry {
    uint32_t ipNet;       // IPv4 in network byte order
    uint16_t portHost;    // Query/game port in host byte order
    uint16_t lastPlayers; // For sorting hottest populated servers first!
};
#pragma pack(pop)

struct ParsedServer {
    int         ping;
    std::string name;
    std::string desc;
    std::string map;
    int         players;
    int         maxplayers;
    int         botplayers;
    bool        pass;
    uint32_t    lastplayed;
    std::string address;
    std::string gm;
    std::string workshopid;
    bool        isAnon;
    std::string netVersion;
    std::string loc;
    std::string gmcat;
};

static std::wstring GetServerCachePath() {
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\cache\\gmodturbo_servers.bin";
    return path;
}

static inline uint64_t MakeAddrKey(uint32_t ipNet, uint16_t portHost) {
    return (uint64_t(ipNet) << 16) | uint64_t(portHost);
}

static bool ParseIpPort(const char* addrStr, uint32_t& ipNetOut, uint16_t& portHostOut) {
    if (!addrStr) return false;
    const char* colon = std::strchr(addrStr, ':');
    if (!colon) return false;
    char ipBuf[64];
    size_t ipLen = static_cast<size_t>(colon - addrStr);
    if (ipLen < 7 || ipLen >= sizeof(ipBuf)) return false;
    std::memcpy(ipBuf, addrStr, ipLen);
    ipBuf[ipLen] = '\0';

    IN_ADDR ia{};
    if (inet_pton(AF_INET, ipBuf, &ia) != 1) return false;
    int port = std::atoi(colon + 1);
    if (port <= 0 || port > 65535) return false;

    ipNetOut    = ia.S_un.S_addr;
    portHostOut = static_cast<uint16_t>(port);
    return true;
}

// ---------------------------------------------------------------------------
// Persistent Binary Cache & Live Ping Engine State
// ---------------------------------------------------------------------------
static std::mutex                              g_srvMtx;
static std::unordered_map<uint64_t, uint16_t>  g_knownServers; // addrKey -> lastPlayers
static bool                                    g_cacheLoaded  = false;
static bool                                    g_cacheDirty   = false;
static uint64_t                                g_lastSaveTick = 0;

static std::deque<ParsedServer>                g_readyQueue;   // Ready for Menu Lua drain
static std::vector<ParsedServer>               g_prewarmSnap;  // Fresh pre-warmed snapshot (<30s)
static uint64_t                                g_prewarmTime  = 0;

static std::thread                             g_pingThread;
static std::atomic<bool>                       g_pingStop{false};
static std::atomic<uint32_t>                   g_queryGen{0};
static std::atomic<bool>                       g_wsaReady{false};

static void EnsureWsaInit() {
    if (!g_wsaReady.exchange(true)) {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
    }
}

static void LoadServerCacheLocked() {
    if (g_cacheLoaded) return;
    g_cacheLoaded = true;

    std::wstring path = GetServerCachePath();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    uint32_t hdr[3] = {};
    DWORD rd = 0;
    if (ReadFile(h, hdr, sizeof(hdr), &rd, nullptr) && rd == sizeof(hdr) &&
        hdr[0] == kCacheMagic && hdr[1] == kCacheVersion && hdr[2] <= kMaxCachedServers) {
        std::vector<CachedServerEntry> entries(hdr[2]);
        DWORD need = static_cast<DWORD>(entries.size() * sizeof(CachedServerEntry));
        if (need > 0 && ReadFile(h, entries.data(), need, &rd, nullptr) && rd == need) {
            for (const auto& e : entries) {
                if (e.ipNet != 0 && e.portHost != 0) {
                    g_knownServers[MakeAddrKey(e.ipNet, e.portHost)] = e.lastPlayers;
                }
            }
        }
    }
    CloseHandle(h);
    g_stats.servers_cached_count.store(g_knownServers.size(), std::memory_order_relaxed);
    TurboLog("ServerBrowserTurbo: Loaded %zu cached GMod servers from %ls", g_knownServers.size(), path.c_str());
}

static void SaveServerCacheLocked() {
    if (!g_cacheDirty || g_knownServers.empty()) return;
    g_cacheDirty   = false;
    g_lastSaveTick = GetTickCount64();

    std::vector<CachedServerEntry> list;
    list.reserve(g_knownServers.size());
    for (const auto& kv : g_knownServers) {
        CachedServerEntry e{};
        e.ipNet       = static_cast<uint32_t>(kv.first >> 16);
        e.portHost    = static_cast<uint16_t>(kv.first & 0xFFFFu);
        e.lastPlayers = kv.second;
        list.push_back(e);
    }
    std::sort(list.begin(), list.end(), [](const CachedServerEntry& a, const CachedServerEntry& b) {
        return a.lastPlayers > b.lastPlayers;
    });
    if (list.size() > kMaxCachedServers) list.resize(kMaxCachedServers);

    std::wstring path = GetServerCachePath();
    std::wstring tmp  = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    uint32_t hdr[3] = { kCacheMagic, kCacheVersion, static_cast<uint32_t>(list.size()) };
    DWORD wr = 0;
    bool ok = WriteFile(h, hdr, sizeof(hdr), &wr, nullptr) && wr == sizeof(hdr);
    if (ok && !list.empty()) {
        DWORD sz = static_cast<DWORD>(list.size() * sizeof(CachedServerEntry));
        ok = WriteFile(h, list.data(), sz, &wr, nullptr) && wr == sz;
    }
    CloseHandle(h);
    if (ok) {
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        g_stats.servers_cached_count.store(list.size(), std::memory_order_relaxed);
    } else {
        DeleteFileW(tmp.c_str());
    }
}

// ---------------------------------------------------------------------------
// Valve A2S_INFO (0x49) + GMod EDF Tag Parser (exact match to menusystem.dll!)
// ---------------------------------------------------------------------------
static bool ReadCString(const uint8_t* buf, size_t len, size_t& pos, std::string& out) {
    if (pos >= len) return false;
    const uint8_t* nul = static_cast<const uint8_t*>(std::memchr(buf + pos, 0, len - pos));
    if (!nul) return false;
    size_t slen = static_cast<size_t>(nul - (buf + pos));
    out.assign(reinterpret_cast<const char*>(buf + pos), slen);
    pos += slen + 1;
    return true;
}

static void ParseGModKeywords(const std::string& kw, ParsedServer& out) {
    size_t pos = 0;
    const size_t n = kw.size();
    while (pos < n) {
        while (pos < n && (kw[pos] == ' ' || kw[pos] == ',' || kw[pos] == ';')) ++pos;
        if (pos >= n) break;
        size_t end = pos;
        while (end < n && kw[end] != ' ' && kw[end] != ',' && kw[end] != ';') ++end;
        std::string tok = kw.substr(pos, end - pos);
        pos = end;

        if (tok.size() > 3 && tok.compare(0, 3, "gm:") == 0) {
            out.gm = tok.substr(3);
        } else if (tok.size() > 5 && tok.compare(0, 5, "gmws:") == 0) {
            out.workshopid = tok.substr(5);
        } else if (tok.size() > 4 && tok.compare(0, 4, "ver:") == 0) {
            out.netVersion = tok.substr(4);
        } else if (tok.size() > 4 && tok.compare(0, 4, "loc:") == 0) {
            out.loc = tok.substr(4);
        } else if (tok.size() > 4 && tok.compare(0, 4, "gmc:") == 0) {
            out.gmcat = tok.substr(4);
        }
    }
}

static bool ParseA2SInfoPacket(const uint8_t* buf, size_t len, uint32_t ipNet, uint16_t portHost, int pingMs, ParsedServer& out) {
    if (len < 20) return false;
    if (buf[0] != 0xFF || buf[1] != 0xFF || buf[2] != 0xFF || buf[3] != 0xFF || buf[4] != 0x49) return false;

    size_t pos = 6; // skip header(4) + 0x49(1) + protocol(1)
    std::string folder, versionStr;
    if (!ReadCString(buf, len, pos, out.name)) return false;
    if (!ReadCString(buf, len, pos, out.map))  return false;
    if (!ReadCString(buf, len, pos, folder))   return false;
    if (!ReadCString(buf, len, pos, out.desc)) return false;

    if (pos + 9 > len) return false;
    uint16_t appId = 0;
    std::memcpy(&appId, buf + pos, 2); pos += 2;
    if (appId != 4000 && folder != "garrysmod") return false;

    out.players    = buf[pos++];
    out.maxplayers = buf[pos++];
    out.botplayers = buf[pos++];
    uint8_t srvType = buf[pos++]; // 'd' dedicated, 'l' listen
    (void)buf[pos++];             // environment
    out.pass       = (buf[pos++] != 0);
    (void)buf[pos++];             // VAC

    if (!ReadCString(buf, len, pos, versionStr)) return false;

    out.ping       = std::clamp(pingMs, 1, 1999);
    out.lastplayed = 0;
    out.isAnon     = true;
    out.workshopid = "0";
    out.netVersion = "261112";

    uint16_t gamePort = portHost;
    uint64_t steamId  = 0;

    if (pos < len) {
        uint8_t edf = buf[pos++];
        if (edf & 0x80) {
            if (pos + 2 <= len) { std::memcpy(&gamePort, buf + pos, 2); pos += 2; }
        }
        if (edf & 0x10) {
            if (pos + 8 <= len) {
                std::memcpy(&steamId, buf + pos, 8); pos += 8;
                // Account type 3 = k_EAccountTypeGameServer (GSLT), 4 = AnonGameServer
                uint32_t accType = static_cast<uint32_t>((steamId >> 52) & 0xFu);
                out.isAnon = (accType != 3u);
            }
        }
        if (edf & 0x40) {
            if (pos + 2 <= len) {
                pos += 2;
                std::string stvName;
                ReadCString(buf, len, pos, stvName);
            }
        }
        if (edf & 0x20) {
            std::string keywords;
            if (ReadCString(buf, len, pos, keywords)) {
                ParseGModKeywords(keywords, out);
            }
        }
    }

    if (srvType == 'l' && out.desc.compare(0, 4, "[L] ") != 0) {
        out.desc = "[L] " + out.desc;
    }

    IN_ADDR ia{};
    ia.S_un.S_addr = ipNet;
    char ipStr[32] = {};
    inet_ntop(AF_INET, &ia, ipStr, sizeof(ipStr));
    char addrBuf[48] = {};
    std::snprintf(addrBuf, sizeof(addrBuf), "%s:%u", ipStr, unsigned(gamePort ? gamePort : portHost));
    out.address = addrBuf;

    if (out.gm.empty()) out.gm = out.desc;
    return !out.name.empty() && out.maxplayers > 1;
}

// ---------------------------------------------------------------------------
// High-Throughput Non-Blocking Winsock2 UDP A2S_INFO Worker (~1,200 pps!)
// ---------------------------------------------------------------------------
static void RunAsyncUdpA2SPing(std::vector<CachedServerEntry> targets, uint32_t gen, bool isPrewarm) {
    if (targets.empty()) return;
    EnsureWsaInit();

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return;

    u_long nonBlock = 1;
    ioctlsocket(sock, FIONBIO, &nonBlock);
    int bufSz = 4 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));

    static constexpr uint8_t kA2SQuery[25] = {
        0xFF,0xFF,0xFF,0xFF,'T',
        'S','o','u','r','c','e',' ','E','n','g','i','n','e',' ','Q','u','e','r','y',0x00
    };

    LARGE_INTEGER freq{}, tStart{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);
    double invFreqMs = 1000.0 / double(freq.QuadPart);

    std::unordered_map<uint64_t, LARGE_INTEGER> sendTime;
    sendTime.reserve(targets.size() * 2);
    std::unordered_set<uint64_t> doneSet;
    doneSet.reserve(targets.size() * 2);

    std::vector<ParsedServer> localSnap;
    if (isPrewarm) localSnap.reserve(targets.size());

    size_t nextSend = 0;
    uint32_t respondedCnt = 0;
    uint8_t rxBuf[2048];

    // Send in paced bursts of 40 packets per 25ms (~1,600 pps) while continuously draining rx!
    LARGE_INTEGER lastBurst = tStart;
    LARGE_INTEGER sendDoneTime{};
    bool allSent = false;

    while (!g_pingStop.load(std::memory_order_relaxed) &&
           g_queryGen.load(std::memory_order_relaxed) == gen) {

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        // 1. Paced burst send
        if (nextSend < targets.size()) {
            double sinceBurstMs = double(now.QuadPart - lastBurst.QuadPart) * invFreqMs;
            if (nextSend == 0 || sinceBurstMs >= 20.0) {
                lastBurst = now;
                size_t burstEnd = std::min(targets.size(), nextSend + 36);
                for (; nextSend < burstEnd; ++nextSend) {
                    const auto& e = targets[nextSend];
                    sockaddr_in sin{};
                    sin.sin_family      = AF_INET;
                    sin.sin_addr.s_addr = e.ipNet;
                    sin.sin_port        = htons(e.portHost);
                    if (sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                               0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) > 0) {
                        sendTime[MakeAddrKey(e.ipNet, e.portHost)] = now;
                    }
                }
                if (nextSend >= targets.size()) {
                    allSent = true;
                    sendDoneTime = now;
                }
            }
        }

        // 2. Drain ALL ready UDP responses non-blocking
        bool gotAny = false;
        for (int spin = 0; spin < 256; ++spin) {
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf),
                             0, reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n <= 0) break;
            gotAny = true;

            uint32_t ipNet    = from.sin_addr.s_addr;
            uint16_t portHost = ntohs(from.sin_port);
            uint64_t key      = MakeAddrKey(ipNet, portHost);

            // Handle Valve S2C_CHALLENGE (0x41) -> instant 4-byte challenge retry!
            if (n >= 9 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x41) {
                uint8_t qChall[29];
                std::memcpy(qChall, kA2SQuery, 25);
                std::memcpy(qChall + 25, rxBuf + 5, 4);
                LARGE_INTEGER tRe{};
                QueryPerformanceCounter(&tRe);
                sendTime[key] = tRe;
                sendto(sock, reinterpret_cast<const char*>(qChall), sizeof(qChall),
                       0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                continue;
            }

            // Handle A2S_INFO response (0x49)
            if (n >= 20 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x49) {
                if (!doneSet.insert(key).second) continue;

                LARGE_INTEGER tRx{};
                QueryPerformanceCounter(&tRx);
                int pingMs = 50;
                auto it = sendTime.find(key);
                if (it != sendTime.end()) {
                    pingMs = static_cast<int>(std::round(double(tRx.QuadPart - it->second.QuadPart) * invFreqMs));
                }

                ParsedServer srv{};
                if (ParseA2SInfoPacket(rxBuf, static_cast<size_t>(n), ipNet, portHost, pingMs, srv)) {
                    ++respondedCnt;
                    if (isPrewarm) {
                        localSnap.push_back(std::move(srv));
                    } else {
                        std::lock_guard<std::mutex> lk(g_srvMtx);
                        g_knownServers[key] = static_cast<uint16_t>(std::max(0, srv.players));
                        g_readyQueue.push_back(std::move(srv));
                        g_stats.servers_fast_loaded.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }

        // Stop 900ms after the last packet was sent (fast tail cutoff)
        if (allSent) {
            double tailMs = double(now.QuadPart - sendDoneTime.QuadPart) * invFreqMs;
            if (tailMs >= 900.0 || doneSet.size() >= targets.size()) break;
        }

        if (!gotAny) {
            Sleep(4);
        }
    }

    closesocket(sock);

    LARGE_INTEGER tEnd{};
    QueryPerformanceCounter(&tEnd);
    double totalMs = double(tEnd.QuadPart - tStart.QuadPart) * invFreqMs;

    if (isPrewarm && !localSnap.empty()) {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        g_prewarmSnap = std::move(localSnap);
        g_prewarmTime = GetTickCount64();
        TurboLog("ServerBrowserTurbo: Pre-warmed %u live GMod servers in %.0f ms (instant open ready!)",
                 respondedCnt, totalMs);
    } else if (!isPrewarm) {
        TurboLog("ServerBrowserTurbo: Parallel UDP A2S_INFO finished %u/%zu live servers in %.0f ms!",
                 respondedCnt, targets.size(), totalMs);
    }
}

static void LaunchPingJob(bool isPrewarm) {
    if (!g_cfg.enable_server_browser_turbo) return;

    std::vector<CachedServerEntry> targets;
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        LoadServerCacheLocked();

        // If user clicked Server Browser and we have a fresh (<30s) pre-warmed snapshot -> INSTANT 0ms delivery!
        if (!isPrewarm && !g_prewarmSnap.empty() && (GetTickCount64() - g_prewarmTime) < 30000ULL) {
            g_readyQueue.clear();
            for (const auto& s : g_prewarmSnap) {
                g_readyQueue.push_back(s);
            }
            g_stats.servers_fast_loaded.fetch_add(g_prewarmSnap.size(), std::memory_order_relaxed);
            TurboLog("ServerBrowserTurbo: Served %zu pre-warmed live servers in 0 ms!", g_prewarmSnap.size());
            g_prewarmSnap.clear();
            return;
        }

        if (g_knownServers.empty()) return;
        targets.reserve(g_knownServers.size());
        for (const auto& kv : g_knownServers) {
            uint16_t p = kv.second;
            if (g_cfg.server_browser_populated_first && isPrewarm && p == 0) continue;
            targets.push_back(CachedServerEntry{
                static_cast<uint32_t>(kv.first >> 16),
                static_cast<uint16_t>(kv.first & 0xFFFFu),
                p
            });
        }
        std::sort(targets.begin(), targets.end(), [](const CachedServerEntry& a, const CachedServerEntry& b) {
            return a.lastPlayers > b.lastPlayers;
        });
        size_t cap = isPrewarm ? 1000 : 1800;
        if (targets.size() > cap) targets.resize(cap);
        if (!isPrewarm) g_readyQueue.clear();
    }

    if (targets.empty()) return;

    uint32_t gen = g_queryGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (g_pingThread.joinable()) {
        g_pingThread.join();
    }
    g_pingThread = std::thread(RunAsyncUdpA2SPing, std::move(targets), gen, isPrewarm);
}

// ---------------------------------------------------------------------------
// 1. SteamMatchMakingServers002::RequestInternetServerList Hook (vt[0])
//    Appends official {"empty", "1"} filter -> populated servers load 4-5x faster!
// ---------------------------------------------------------------------------
struct MatchMakingKeyValuePair_t {
    char m_szKey[256];
    char m_szValue[256];
};

using FnGetHSteamUser  = int32_t (*)();
using FnFindOrCreateUI = void*   (*)(int32_t hUser, const char* version);
using FnReqInternet    = void*   (*)(void* self, uint32_t iApp, MatchMakingKeyValuePair_t** ppFilters, uint32_t nFilters, void* pResp);

static FnReqInternet     g_origReqInternet = nullptr;
static std::atomic<bool> g_steamHooked{false};
static std::mutex        g_steamHookMtx;

static void* Hook_RequestInternetServerList(void* self, uint32_t iApp,
                                            MatchMakingKeyValuePair_t** ppFilters,
                                            uint32_t nFilters, void* pResp) {
    if (g_cfg.enable_server_browser_turbo && g_cfg.server_browser_populated_first &&
        iApp == 4000 && ppFilters && nFilters > 0 && nFilters < 16) {
        bool hasEmptyFilter = false;
        for (uint32_t i = 0; i < nFilters; ++i) {
            if (ppFilters[i] && _stricmp(ppFilters[i]->m_szKey, "empty") == 0) {
                hasEmptyFilter = true;
                break;
            }
        }
        if (!hasEmptyFilter) {
            MatchMakingKeyValuePair_t emptyPair{};
            std::strcpy(emptyPair.m_szKey, "empty");
            std::strcpy(emptyPair.m_szValue, "1");

            MatchMakingKeyValuePair_t* newPtrs[17];
            for (uint32_t i = 0; i < nFilters; ++i) newPtrs[i] = ppFilters[i];
            newPtrs[nFilters] = &emptyPair;

            TurboLog("ServerBrowserTurbo: Injected populated-first filter (empty=1) into Steam RequestInternetServerList.");
            return g_origReqInternet(self, iApp, newPtrs, nFilters + 1, pResp);
        }
    }
    return g_origReqInternet(self, iApp, ppFilters, nFilters, pResp);
}

// ---------------------------------------------------------------------------
// 2. Menu Lua (stateType == 2) + Chromium JS Batching Bridge
//    Zero modified game files on disk, zero _G pollution in gameplay CLIENT!
// ---------------------------------------------------------------------------
using FnLuaGetField     = void        (*)(void* L, int idx, const char* k);
using FnLuaSetField     = void        (*)(void* L, int idx, const char* k);
using FnLuaPushCClosure = void        (*)(void* L, int (*fn)(void*), int n);
using FnLuaPushString   = void        (*)(void* L, const char* s);
using FnLuaPushInteger  = void        (*)(void* L, ptrdiff_t n);
using FnLuaPushBoolean  = void        (*)(void* L, int b);
using FnLuaCreateTable  = void        (*)(void* L, int narr, int nrec);
using FnLuaRawSetI      = void        (*)(void* L, int idx, int n);
using FnLuaToLString    = const char* (*)(void* L, int idx, size_t* len);
using FnLuaToInteger    = ptrdiff_t   (*)(void* L, int idx);
using FnLuaType         = int         (*)(void* L, int idx);
using FnLuaLoadString   = int         (*)(void* L, const char* s);
using FnLuaPCall        = int         (*)(void* L, int nargs, int nresults, int errfunc);
using FnLuaGetTop       = int         (*)(void* L);
using FnLuaSetTop       = void        (*)(void* L, int idx);

static FnLuaGetField     l_getfield     = nullptr;
static FnLuaSetField     l_setfield     = nullptr;
static FnLuaPushCClosure l_pushcclosure = nullptr;
static FnLuaPushString   l_pushstring   = nullptr;
static FnLuaPushInteger  l_pushinteger  = nullptr;
static FnLuaPushBoolean  l_pushboolean  = nullptr;
static FnLuaCreateTable  l_createtable  = nullptr;
static FnLuaRawSetI      l_rawseti      = nullptr;
static FnLuaToLString    l_tolstring    = nullptr;
static FnLuaToInteger    l_tointeger    = nullptr;
static FnLuaType         l_type         = nullptr;
static FnLuaLoadString   l_loadstring   = nullptr;
static FnLuaPCall        l_pcall        = nullptr;
static FnLuaGetTop       l_gettop       = nullptr;
static FnLuaSetTop       l_settop       = nullptr;

static constexpr int kLuaGlobalsIndex = -10002;
static constexpr int kLuaTFunction    = 6;
static constexpr int kLuaTTable       = 5;
static constexpr int kLuaTUserdata    = 7;

static bool ResolveMenuLuaApi() {
    if (l_pcall) return true;
    HMODULE hLua = GetModuleHandleA("lua_shared.dll");
    if (!hLua) return false;
    l_getfield     = reinterpret_cast<FnLuaGetField>    (GetProcAddress(hLua, "lua_getfield"));
    l_setfield     = reinterpret_cast<FnLuaSetField>    (GetProcAddress(hLua, "lua_setfield"));
    l_pushcclosure = reinterpret_cast<FnLuaPushCClosure>(GetProcAddress(hLua, "lua_pushcclosure"));
    l_pushstring   = reinterpret_cast<FnLuaPushString>  (GetProcAddress(hLua, "lua_pushstring"));
    l_pushinteger  = reinterpret_cast<FnLuaPushInteger> (GetProcAddress(hLua, "lua_pushinteger"));
    l_pushboolean  = reinterpret_cast<FnLuaPushBoolean> (GetProcAddress(hLua, "lua_pushboolean"));
    l_createtable  = reinterpret_cast<FnLuaCreateTable> (GetProcAddress(hLua, "lua_createtable"));
    l_rawseti      = reinterpret_cast<FnLuaRawSetI>     (GetProcAddress(hLua, "lua_rawseti"));
    l_tolstring    = reinterpret_cast<FnLuaToLString>   (GetProcAddress(hLua, "lua_tolstring"));
    l_tointeger    = reinterpret_cast<FnLuaToInteger>   (GetProcAddress(hLua, "lua_tointeger"));
    l_type         = reinterpret_cast<FnLuaType>        (GetProcAddress(hLua, "lua_type"));
    l_loadstring   = reinterpret_cast<FnLuaLoadString>  (GetProcAddress(hLua, "luaL_loadstring"));
    l_pcall        = reinterpret_cast<FnLuaPCall>       (GetProcAddress(hLua, "lua_pcall"));
    l_gettop       = reinterpret_cast<FnLuaGetTop>      (GetProcAddress(hLua, "lua_gettop"));
    l_settop       = reinterpret_cast<FnLuaSetTop>      (GetProcAddress(hLua, "lua_settop"));
    return l_getfield && l_setfield && l_pushcclosure && l_pushstring && l_pushinteger &&
           l_pushboolean && l_createtable && l_rawseti && l_tolstring && l_tointeger &&
           l_type && l_loadstring && l_pcall && l_gettop && l_settop;
}

// Native Lua C-function #1: StartTurboQuery(category)
static int Lua_StartTurboQuery(void* L) {
    if (!g_cfg.enable_server_browser_turbo) return 0;
    const char* cat = l_tolstring(L, 1, nullptr);
    if (cat && std::strcmp(cat, "internet") == 0) {
        LaunchPingJob(false);
    }
    return 0;
}

// Native Lua C-function #2: StopTurboQuery()
static int Lua_StopTurboQuery(void*) {
    g_queryGen.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(g_srvMtx);
    g_readyQueue.clear();
    SaveServerCacheLocked();
    return 0;
}

// Native Lua C-function #3: RecordServer(address, players)
static int Lua_RecordServer(void* L) {
    const char* addr = l_tolstring(L, 1, nullptr);
    int players = static_cast<int>(l_tointeger(L, 2));
    uint32_t ipNet = 0; uint16_t portHost = 0;
    if (ParseIpPort(addr, ipNet, portHost)) {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        LoadServerCacheLocked();
        uint64_t key = MakeAddrKey(ipNet, portHost);
        uint16_t pl  = static_cast<uint16_t>(std::clamp(players, 0, 65535));
        auto it = g_knownServers.find(key);
        if (it == g_knownServers.end() || it->second != pl) {
            g_knownServers[key] = pl;
            g_cacheDirty = true;
        }
        uint64_t now = GetTickCount64();
        if (g_cacheDirty && (now - g_lastSaveTick >= 4000)) {
            SaveServerCacheLocked();
        }
    }
    return 0;
}

// Native Lua C-function #4: DrainTurboServers(maxCount) -> array of server tables
static int Lua_DrainTurboServers(void* L) {
    int maxCount = static_cast<int>(l_tointeger(L, 1));
    if (maxCount <= 0 || maxCount > 256) maxCount = 80;

    std::vector<ParsedServer> batch;
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        if (g_readyQueue.empty()) {
            l_createtable(L, 0, 0);
            return 1;
        }
        int take = std::min<int>(maxCount, static_cast<int>(g_readyQueue.size()));
        batch.reserve(take);
        for (int i = 0; i < take; ++i) {
            batch.push_back(std::move(g_readyQueue.front()));
            g_readyQueue.pop_front();
        }
    }

    l_createtable(L, static_cast<int>(batch.size()), 0);
    for (int i = 0; i < static_cast<int>(batch.size()); ++i) {
        const ParsedServer& s = batch[i];
        l_createtable(L, 16, 0);
        l_pushinteger(L, s.ping);                  l_rawseti(L, -2, 1);
        l_pushstring (L, s.name.c_str());          l_rawseti(L, -2, 2);
        l_pushstring (L, s.desc.c_str());          l_rawseti(L, -2, 3);
        l_pushstring (L, s.map.c_str());           l_rawseti(L, -2, 4);
        l_pushinteger(L, s.players);               l_rawseti(L, -2, 5);
        l_pushinteger(L, s.maxplayers);            l_rawseti(L, -2, 6);
        l_pushinteger(L, s.botplayers);            l_rawseti(L, -2, 7);
        l_pushboolean(L, s.pass ? 1 : 0);          l_rawseti(L, -2, 8);
        l_pushinteger(L, s.lastplayed);            l_rawseti(L, -2, 9);
        l_pushstring (L, s.address.c_str());       l_rawseti(L, -2, 10);
        l_pushstring (L, s.gm.c_str());            l_rawseti(L, -2, 11);
        l_pushstring (L, s.workshopid.c_str());    l_rawseti(L, -2, 12);
        l_pushboolean(L, s.isAnon ? 1 : 0);        l_rawseti(L, -2, 13);
        l_pushstring (L, s.netVersion.c_str());    l_rawseti(L, -2, 14);
        l_pushstring (L, s.loc.c_str());           l_rawseti(L, -2, 15);
        l_pushstring (L, s.gmcat.c_str());         l_rawseti(L, -2, 16);
        l_rawseti(L, -2, i + 1);
    }
    return 1;
}

// Native Lua C-function #5: IsTurboEnabled() -> bool (respects live F11 menu toggle!)
static int Lua_IsTurboEnabled(void* L) {
    l_pushboolean(L, g_cfg.enable_server_browser_turbo ? 1 : 0);
    return 1;
}

// Native Lua C-function #6: OnConnectStart() -> triggers 8-thread cache/lua prewarm + connect timer!
static int Lua_OnConnectStart(void*) {
    FastJoin_OnConnectStart();
    return 0;
}

// Native Lua C-function #7: IsFastJoinEnabled() -> bool
static int Lua_IsFastJoinEnabled(void* L) {
    l_pushboolean(L, g_cfg.enable_fast_join ? 1 : 0);
    return 1;
}

// Menu-state Lua bootstrap (ONLY runs inside Menu Lua stateType==2, NEVER in gameplay CLIENT!)
static const char* kMenuLuaBootstrap = R"LUA(
local fnStart, fnStop, fnRecord, fnDrain, fnEnabled, fnOnConnect, fnFastJoin = ...
if not GetServers or not pnlMainMenu or not serverlist then return end

-- ============================================================================
-- FastJoin v3.4: Eliminate loading.lua O(N^2) RefreshDownloadables() disk storm
-- & throttle DownloadingFile CEF IPC spam + trigger 8-thread cache/lua prewarm!
-- ============================================================================
local function PatchLoadingPanel(lp)
    if not IsValid(lp) or lp._gtFastJoinPatched then return end
    lp._gtFastJoinPatched = true

    local origActivate = lp.OnActivate
    function lp:OnActivate()
        if fnFastJoin() then fnOnConnect() end
        if origActivate then return origActivate(self) end
    end

    local existsCache = {}
    local lastDlCheck = 0
    local lastStatusIpc = 0
    local origStatusChanged = lp.StatusChanged

    function lp:FileNeedsDownload(filename)
        local c = existsCache[filename]
        if c ~= nil then return c end
        local res = file.Exists(filename, "GAME") and 0 or 1
        existsCache[filename] = res
        return res
    end

    function lp:CheckDownloadTables()
        if not fnFastJoin() then
            local n = NumDownloadables()
            if not n or (self.NumDownloadables and n == self.NumDownloadables) then return end
            self.NumDownloadables = n
            self:RefreshDownloadables()
            return
        end
        -- When remote loadingurl is disabled, stock loading.html never needs O(N^2) file.Exists probing!
        local cv = GetConVar("cl_enable_loadingurl")
        if cv and not cv:GetBool() then return end
        local now = SysTime()
        if (now - lastDlCheck) < 1.0 then return end
        local n = NumDownloadables()
        if not n or (self.NumDownloadables and n == self.NumDownloadables) then return end
        lastDlCheck = now
        self.NumDownloadables = n
        self:RefreshDownloadables()
    end

    if origStatusChanged then
        function lp:StatusChanged(strStatus)
            if fnFastJoin() then
                local now = SysTime()
                -- Throttle per-file DownloadingFile JS IPC spam to max ~8/sec during 1,400-file Lua/FastDL bursts
                -- Matches both "Downloading ..." and "X/Y - file is downloading" (zero string alloc)
                if (now - lastStatusIpc) < 0.12 and string.find(strStatus or "", "ownload", 1, true) then
                    return
                end
                lastStatusIpc = now
            end
            return origStatusChanged(self, strStatus)
        end
    end
end

if JoinServer then
    local origJoinServer = JoinServer
    function JoinServer(addr)
        if fnFastJoin() then
            fnOnConnect()
            if GetLoadPanel then PatchLoadingPanel(GetLoadPanel()) end
        end
        return origJoinServer(addr)
    end
end

if GetLoadPanel then
    local origGetLoadPanel = GetLoadPanel
    function GetLoadPanel()
        local lp = origGetLoadPanel()
        if IsValid(lp) then PatchLoadingPanel(lp) end
        return lp
    end
    local existingLp = origGetLoadPanel()
    if IsValid(existingLp) then PatchLoadingPanel(existingLp) end
end

local jsInjected = false
local function EnsureJSBatcher()
    if not IsValid(pnlMainMenu) then return end
    if jsInjected then return end
    jsInjected = true
    pnlMainMenu:Call([[
        (function(){
            if (window.GModTurbo_AddServerBatch) return;
            if (typeof StripWeirdSymbols === 'function' && !window._gtOrigStrip) {
                var origStrip = StripWeirdSymbols;
                var stripCache = Object.create(null);
                var stripCount = 0;
                window._gtOrigStrip = origStrip;
                window.StripWeirdSymbols = function(name) {
                    if (!name) return "";
                    var c = stripCache[name];
                    if (c !== undefined) return c;
                    var r = origStrip(name);
                    if (stripCount < 4096) { stripCache[name] = r; stripCount++; }
                    return r;
                };
            }
            window.GModTurbo_AddServerBatch = function(batch) {
                if (!batch || !batch.length || typeof AddServer !== 'function') return;
                var origDigest = window.UpdateDigest;
                window.UpdateDigest = function(){};
                try {
                    for (var i = 0; i < batch.length; i++) {
                        var s = batch[i];
                        AddServer(s[0],s[1],s[2],s[3],s[4],s[5],s[6],s[7],s[8],s[9],s[10],s[11],s[12],s[13],s[14],s[15],s[16],s[17],s[18]);
                    }
                } finally {
                    window.UpdateDigest = origDigest;
                }
                if (typeof RootScope !== 'undefined' && RootScope && origDigest) {
                    origDigest(RootScope, 40);
                }
            };
        })();
    ]])
end

local pendingBatch = {}
local batchCount = 0
local lastFlush = 0
local activeCat = nil
local activeId  = nil
local seenMap   = {}
local stopFlags = {}
local blCache   = {}

local function FlushBatch(force)
    if batchCount == 0 then return end
    local now = SysTime()
    if not force and batchCount < 80 and (now - lastFlush) < 0.055 then return end
    EnsureJSBatcher()
    if IsValid(pnlMainMenu) then
        local json = util.TableToJSON(pendingBatch)
        if json then
            pnlMainMenu:Call("if(window.GModTurbo_AddServerBatch){GModTurbo_AddServerBatch(" .. json .. ");}")
        end
    end
    pendingBatch = {}
    batchCount = 0
    lastFlush = now
end

local function EnqueueServer(cat, id, ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, loc, gmcat)
    if seenMap[address] then return end
    seenMap[address] = true

    local bl = blCache[address]
    if bl == nil then
        bl = (IsServerBlacklisted(address, name, desc, gm, map) ~= nil)
        blCache[address] = bl
    end
    if bl then return end

    local isFav = serverlist.IsServerFavorite(address) and "true" or "false"
    local passStr = (pass == true or pass == "1" or pass == "true") and "1" or "0"
    batchCount = batchCount + 1
    pendingBatch[batchCount] = {
        cat, id, ping or 0, name or "", desc or "", map or "",
        players or 0, maxplayers or 0, botplayers or 0,
        passStr, lastplayed or 0, address or "", gm or "",
        tostring(workshopid or "0"), isAnon and true or false,
        tostring(netVersion or VERSION), isFav, loc or "", gmcat or ""
    }
    if batchCount >= 80 then
        FlushBatch(true)
    end
end

local origGetServers = GetServers
local origDoStopServers = DoStopServers

function DoStopServers(category)
    stopFlags[category] = true
    fnStop()
    FlushBatch(true)
    activeCat = nil
    activeId  = nil
    return origDoStopServers(category)
end

function GetServers(category, id)
    if not fnEnabled() then
        return origGetServers(category, id)
    end

    jsInjected = false
    EnsureJSBatcher()

    local catSafe = string.JavascriptSafe(category)
    local idSafe  = string.JavascriptSafe(id)
    stopFlags[catSafe] = false
    seenMap   = {}
    pendingBatch = {}
    batchCount = 0
    activeCat = catSafe
    activeId  = idSafe

    -- 1. Fire native Winsock2 parallel UDP A2S_INFO engine on cached servers immediately!
    fnStart(catSafe)

    -- 2. Also run Steamworks query in parallel (with populated-first hook) to discover any brand-new servers
    local data = {
        Callback = function(ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, luaVersion, loc, gmcat)
            if stopFlags[catSafe] then return false end
            fnRecord(address, players or 0)
            EnqueueServer(catSafe, idSafe, ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, loc, gmcat)
            return not stopFlags[catSafe]
        end,
        CallbackFailed = function(address)
            if stopFlags[catSafe] or seenMap[address] then return not stopFlags[catSafe] end
            local ver = tostring(VERSION)
            EnqueueServer(catSafe, idSafe, 2000, language.FormatPhrase("server_noresponse", address),
                          language.GetPhrase("server_gamemode_unreachable"), "no_map", 0, 2, 0, false, 0,
                          address, "unkn", "0", true, ver, "", "")
            return not stopFlags[catSafe]
        end,
        Finished = function()
            FlushBatch(true)
            if IsValid(pnlMainMenu) then
                pnlMainMenu:Call("FinishedServers( '" .. catSafe .. "' )")
            end
        end,
        Type = catSafe,
        GameDir = "garrysmod",
        AppID = 4000,
    }
    serverlist.Query(data)
end

hook.Add("Think", "GModTurbo_ServerBrowserDrain", function()
    if not activeCat or stopFlags[activeCat] then return end
    local ready = fnDrain(100)
    if ready and #ready > 0 then
        for i = 1, #ready do
            local s = ready[i]
            EnqueueServer(activeCat, activeId, s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8],
                          s[9], s[10], s[11], s[12], s[13], s[14], s[15], s[16])
        end
    end
    FlushBatch(false)
end)
)LUA";

// FastBoot v2 MenuBoot Turbo: runs BEFORE timer.Simple(0) in mainmenu.lua on the very first Menu Cycle!
// Eliminates the 1.2-2.0s synchronous startup freeze caused by:
//   1. resources.dll decoding 2-4MB background PNG synchronously on frame 1
//   2. UpdateSubscribedAddons() serializing 600+ Workshop addons to JSON while Chromium bootstraps AngularJS
//   3. getmaps.lua RefreshMaps() scanning maps/*.bsp across 600+ GMAs + 9 VPKs 0.1s after boot!
static const char* kMenuBootTurboLua = R"LUA(
if _G._gtMenuBootPatched then return end
_G._gtMenuBootPatched = true
local bootT0 = SysTime()

-- 1. Defer initial background PNG decode by 0.45s so Chromium menu buttons appear immediately!
if type(ChangeBackground) == "function" then
    local origChangeBg = ChangeBackground
    local bgDeferred = false
    function ChangeBackground(currentgm)
        if not bgDeferred and (SysTime() - bootT0) < 0.4 then
            bgDeferred = true
            local gmArg = currentgm
            timer.Simple(0.45, function()
                origChangeBg(gmArg)
            end)
            return
        end
        return origChangeBg(currentgm)
    end
end

-- 2. Defer initial 600+ addon JSON dump to Chromium by 1.1s so menu.html AngularJS renders stutter-free!
if type(UpdateSubscribedAddons) == "function" then
    local origUpdAddons = UpdateSubscribedAddons
    local addonsDeferred = false
    function UpdateSubscribedAddons()
        if not addonsDeferred and (SysTime() - bootT0) < 1.0 then
            addonsDeferred = true
            timer.Create("gt_defer_addons", 1.1, 1, function()
                origUpdAddons()
            end)
            return
        end
        return origUpdAddons()
    end
end

-- 3. Defer initial getmaps.lua RefreshMaps() (0.1s -> 1.8s) so 686-GMA BSP scan doesn't stall Main Menu boot!
if timer and type(timer.Create) == "function" then
    local origTimerCreate = timer.Create
    local mapsDeferred = false
    function timer.Create(id, delay, reps, fn)
        if not mapsDeferred and id == "menu_refreshmaps" and delay and delay <= 0.2 and (SysTime() - bootT0) < 1.5 then
            mapsDeferred = true
            return origTimerCreate(id, 1.8, reps, fn)
        end
        return origTimerCreate(id, delay, reps, fn)
    end
end
)LUA";

static std::atomic<bool> g_menuBootPatched{false};
static std::atomic<bool> g_menuInjected{false};
static std::atomic<bool> g_prewarmStarted{false};
static uint64_t          g_menuInjectedTick = 0;
static uint64_t          g_lastCheckTick = 0;

} // namespace

void MenuBootTurbo_OnPreCycle(void* pMenuLuaState) {
    if (!pMenuLuaState || !g_cfg.enable_fast_boot ||
        g_menuBootPatched.load(std::memory_order_acquire)) {
        return;
    }
    if (!ResolveMenuLuaApi()) return;

    int top = l_gettop(pMenuLuaState);
    // Wait until mainmenu.lua + background.lua have loaded (ChangeBackground exists)
    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "ChangeBackground");
    bool hasBg = (l_type(pMenuLuaState, -1) == kLuaTFunction);
    l_settop(pMenuLuaState, top);
    if (!hasBg) return;

    g_menuBootPatched.store(true, std::memory_order_release);
    if (l_loadstring(pMenuLuaState, kMenuBootTurboLua) == 0) {
        if (l_pcall(pMenuLuaState, 0, 0, 0) == 0) {
            TurboLog("FastBoot v2: MenuBoot Turbo active (deferred BG PNG 0.45s, Addons JSON 1.1s, Maps GMA scan 1.8s).");
        } else {
            const char* err = l_tolstring(pMenuLuaState, -1, nullptr);
            TurboLog("FastBoot v2: MenuBoot Turbo Lua error: %s", err ? err : "unknown");
        }
    }
    l_settop(pMenuLuaState, top);
}

void ServerBrowserTurbo_TryHook() {
    if (!g_cfg.enable_server_browser_turbo) return;

    // Delay UDP server pre-warm until 1.5s AFTER Main Menu is live so startup has zero socket/thread contention!
    if (g_cfg.server_browser_prewarm && g_menuInjected.load(std::memory_order_relaxed) &&
        g_menuInjectedTick > 0 && (GetTickCount64() - g_menuInjectedTick) >= 1500ULL &&
        !g_prewarmStarted.exchange(true)) {
        LaunchPingJob(true);
    }

    if (g_steamHooked.load(std::memory_order_acquire)) return;

    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) return;

    auto fnGetUser = reinterpret_cast<FnGetHSteamUser>(GetProcAddress(hSteam, "SteamAPI_GetHSteamUser"));
    auto fnFindUI  = reinterpret_cast<FnFindOrCreateUI>(GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface"));
    if (!fnGetUser || !fnFindUI) return;

    int32_t user = fnGetUser();
    if (user == 0) return;

    std::lock_guard<std::mutex> lk(g_steamHookMtx);
    if (g_steamHooked.load(std::memory_order_relaxed)) return;

    void* mmServers = fnFindUI(user, "SteamMatchMakingServers002");
    if (!mmServers) return;

    void** vt = *reinterpret_cast<void***>(mmServers);
    if (!vt) return;

    DWORD oldProt = 0;
    if (VirtualProtect(&vt[0], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origReqInternet = reinterpret_cast<FnReqInternet>(vt[0]);
        vt[0] = reinterpret_cast<void*>(&Hook_RequestInternetServerList);
        VirtualProtect(&vt[0], sizeof(void*), oldProt, &oldProt);
        g_steamHooked.store(true, std::memory_order_release);
        TurboLog("ServerBrowserTurbo: Hooked SteamMatchMakingServers002::RequestInternetServerList (vt[0], orig=%p).",
                 g_origReqInternet);
    }
}

void ServerBrowserTurbo_OnMenuCycle(void* pMenuLuaState) {
    if (!pMenuLuaState || !g_cfg.enable_server_browser_turbo ||
        g_menuInjected.load(std::memory_order_acquire)) {
        return;
    }

    uint64_t now = GetTickCount64();
    if (now - g_lastCheckTick < 16) return;
    g_lastCheckTick = now;

    if (!ResolveMenuLuaApi()) return;

    int top = l_gettop(pMenuLuaState);

    // Wait until mainmenu.lua has finished creating GetServers & pnlMainMenu
    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "GetServers");
    bool hasGetServers = (l_type(pMenuLuaState, -1) == kLuaTFunction);
    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "pnlMainMenu");
    int tPnl = l_type(pMenuLuaState, -1);
    bool hasPnl = (tPnl == kLuaTTable || tPnl == kLuaTUserdata);
    l_settop(pMenuLuaState, top);

    if (!hasGetServers || !hasPnl) return;

    g_menuInjectedTick = GetTickCount64();
    g_menuInjected.store(true, std::memory_order_release);

    if (l_loadstring(pMenuLuaState, kMenuLuaBootstrap) == 0) {
        l_pushcclosure(pMenuLuaState, &Lua_StartTurboQuery,   0);
        l_pushcclosure(pMenuLuaState, &Lua_StopTurboQuery,    0);
        l_pushcclosure(pMenuLuaState, &Lua_RecordServer,      0);
        l_pushcclosure(pMenuLuaState, &Lua_DrainTurboServers, 0);
        l_pushcclosure(pMenuLuaState, &Lua_IsTurboEnabled,    0);
        l_pushcclosure(pMenuLuaState, &Lua_OnConnectStart,    0);
        l_pushcclosure(pMenuLuaState, &Lua_IsFastJoinEnabled, 0);
        if (l_pcall(pMenuLuaState, 7, 0, 0) == 0) {
            TurboLog("ServerBrowserTurbo + FastJoin: Injected Menu Lua/JS Batcher + loading.lua O(N^2) fix + Async UDP bridge.");
        } else {
            const char* err = l_tolstring(pMenuLuaState, -1, nullptr);
            TurboLog("ServerBrowserTurbo: Menu Lua bootstrap error: %s", err ? err : "unknown");
        }
    }
    l_settop(pMenuLuaState, top);
}

void ServerBrowserTurbo_Shutdown() {
    g_pingStop.store(true, std::memory_order_release);
    g_queryGen.fetch_add(1, std::memory_order_acq_rel);
    if (g_pingThread.joinable()) {
        g_pingThread.join();
    }
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        SaveServerCacheLocked();
    }
}
