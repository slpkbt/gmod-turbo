#include "process_storage.h"
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "config.h"
#include "server_browser_common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sbt;

// ---------------------------------------------------------------------------
// GModTurbo v6.2: Multi-Threaded Server Browser Mega-Search (All Categories)
//   1. Multi-Threaded Winsock2 UDP A2S_INFO Worker Pool (8..16 sockets/threads,
//      WSAPoll, 48 concurrent in-flight/worker, S2C_CHALLENGE + 180ms retry):
//      - Queries ALL categories: internet, favorite, history, lan (+ broadcast), friends
//      - Populated-first priority ordering (0.15-0.35s for live populated servers,
//        ~1s for full cache across all gamemodes, up to 16,384 cached servers)
//   2. Persistent Binary Cache v2 (garrysmod\cache\gmodturbo_servers.bin):
//      - Stores IPv4, QueryPort, GamePort, LastPlayers, and CategoryBitmask
//      - Seamless v1 -> v2 auto-migration + per-category 0ms pre-warm snapshots
//   3. Parallel IP / Port Probe (FindServersAtAddress):
//      - Resolves DNS + sweeps all 12 standard ports simultaneously in < 100-450ms
//   4. Menu Lua + Chromium AngularJS Batcher (zero modified disk files):
//      - 150-server IPC batches / 25ms, memoized DoWeHaveMap & StripWeirdSymbols,
//        and O(1) incremental UpdateGamemodeInfo (kills Sandbox/DarkRP UI freeze)
// ---------------------------------------------------------------------------

namespace {

static std::wstring GetServerCachePath() {
    std::wstring path(g_moduleDir);
    for (int i = 0; i < 2; ++i) {
        size_t pos = path.find_last_of(L"\\/");
        if (pos != std::wstring::npos) path.resize(pos);
    }
    path += L"\\garrysmod\\cache\\gmodturbo_servers.bin";
    return path;
}

struct KnownServerInfo {
    uint16_t lastPlayers = 0;
    uint16_t catMask     = CAT_NONE;
    uint16_t gamePort    = 0;
};

// ---------------------------------------------------------------------------
// Persistent Binary Cache & Multi-Thread Ping Engine State
// ---------------------------------------------------------------------------
static std::mutex                                   g_srvMtx;
static std::unordered_map<uint64_t, KnownServerInfo> g_knownServers;   // queryKey -> info
static std::unordered_map<uint64_t, uint64_t>        g_gameToQueryKey; // gameKey  -> queryKey
static bool                                         g_cacheLoaded  = false;
static bool                                         g_cacheDirty   = false;
static uint64_t                                     g_lastSaveTick = 0;

static std::deque<ParsedServer>                     g_readyQueue;   // Active browser drain queue
static std::vector<ParsedServer>                    g_prewarmSnap;  // Fresh multi-category prewarm (<45s)
static uint64_t                                     g_prewarmTime  = 0;

static ProcessStorage<std::thread> g_coordThreadStorage;
static auto& g_coordThread = g_coordThreadStorage.get();
static std::atomic<bool>                            g_pingStop{false};
static std::atomic<uint32_t>                        g_queryGen{0};
static std::atomic<bool>                            g_wsaReady{false};

// Parallel IP/Port probe state (FindServersAtAddress)
static std::mutex                                   g_probeMtx;
static ProcessStorage<std::thread> g_probeThreadStorage;
static auto& g_probeThread = g_probeThreadStorage.get();
static std::atomic<uint32_t>                        g_probeGen{0};
static std::vector<ParsedServer>                    g_probeResults;
static bool                                         g_probeHasUpdate = false;
static bool                                         g_probeFinished  = false;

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
        hdr[0] == kCacheMagic && hdr[2] <= kMaxCachedServers) {
        if (hdr[1] == kCacheVersionV2) {
            std::vector<CachedServerEntry> entries(hdr[2]);
            DWORD need = static_cast<DWORD>(entries.size() * sizeof(CachedServerEntry));
            if (need > 0 && ReadFile(h, entries.data(), need, &rd, nullptr) && rd == need) {
                for (const auto& e : entries) {
                    if (e.ipNet != 0 && e.portHost != 0) {
                        uint64_t qKey = MakeAddrKey(e.ipNet, e.portHost);
                        uint16_t gPort = e.gamePort ? e.gamePort : e.portHost;
                        uint16_t mask = e.catMask ? e.catMask : CAT_INTERNET;
                        g_knownServers[qKey] = KnownServerInfo{e.lastPlayers, mask, gPort};
                        g_gameToQueryKey[MakeAddrKey(e.ipNet, gPort)] = qKey;
                    }
                }
            }
        } else if (hdr[1] == kCacheVersionV1) {
            std::vector<CachedServerEntryV1> entries(hdr[2]);
            DWORD need = static_cast<DWORD>(entries.size() * sizeof(CachedServerEntryV1));
            if (need > 0 && ReadFile(h, entries.data(), need, &rd, nullptr) && rd == need) {
                for (const auto& e : entries) {
                    if (e.ipNet != 0 && e.portHost != 0) {
                        uint64_t qKey = MakeAddrKey(e.ipNet, e.portHost);
                        g_knownServers[qKey] = KnownServerInfo{e.lastPlayers, CAT_INTERNET, e.portHost};
                        g_gameToQueryKey[qKey] = qKey;
                    }
                }
                g_cacheDirty = !entries.empty();
            }
        }
    }
    CloseHandle(h);
    g_stats.servers_cached_count.store(g_knownServers.size(), std::memory_order_relaxed);
    TurboLog("ServerBrowserTurbo: Loaded %zu cached GMod servers (v2) from %ls", g_knownServers.size(), path.c_str());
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
        e.lastPlayers = kv.second.lastPlayers;
        e.catMask     = kv.second.catMask ? kv.second.catMask : CAT_INTERNET;
        e.gamePort    = kv.second.gamePort ? kv.second.gamePort : e.portHost;
        list.push_back(e);
    }
    std::sort(list.begin(), list.end(), [](const CachedServerEntry& a, const CachedServerEntry& b) {
        bool aFav = (a.catMask & (CAT_FAVORITE | CAT_HISTORY)) != 0;
        bool bFav = (b.catMask & (CAT_FAVORITE | CAT_HISTORY)) != 0;
        if (aFav != bFav) return aFav > bFav;
        return a.lastPlayers > b.lastPlayers;
    });
    if (list.size() > kMaxCachedServers) list.resize(kMaxCachedServers);

    std::wstring path = GetServerCachePath();
    std::wstring tmp  = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    uint32_t hdr[3] = { kCacheMagic, kCacheVersionV2, static_cast<uint32_t>(list.size()) };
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

// Valve A2S_INFO parser + kA2SQuery + DisableUdpConnReset live in server_browser_common.h

struct InFlightQuery {
    uint64_t      key;
    uint32_t      ipNet;
    uint16_t      portHost;
    uint16_t      catMask;
    LARGE_INTEGER firstSend;
    LARGE_INTEGER lastSend;
    uint8_t       retries;
    uint8_t       hasChall;
    uint8_t       chall[4];
};

struct SweepContext {
    std::vector<CachedServerEntry> targets;
    std::atomic<size_t>            nextIdx{0};
    std::atomic<uint32_t>          responded{0};
    std::atomic<uint32_t>          sentCount{0};
    std::atomic<uint32_t>          sendErrCount{0};
    std::atomic<int>               lastSendErr{0};
    std::atomic<uint32_t>          challRx{0};
    std::atomic<uint32_t>          ok49Rx{0};
    std::atomic<uint32_t>          parseFail{0};
    std::atomic<uint32_t>          splitRx{0};
    std::atomic<uint32_t>          connResetRx{0};
    std::atomic<uint32_t>          otherRx{0};
    std::atomic<int64_t>           nextPaceTick{0};
    int64_t                        ticksPerPkt = 0;
    uint32_t                       bindIpNet  = 0; // 0 = INADDR_ANY
    uint32_t                       gen        = 0;
    uint16_t                       queryCat   = CAT_INTERNET;
    bool                           isPrewarm  = false;
    bool                           lanBcast   = false;
    double                         invFreqMs  = 0.0;

    std::mutex                     snapMtx;
    std::vector<ParsedServer>      prewarmResults;
};

static std::string IpNetToStr(uint32_t ipNet) {
    if (ipNet == 0) return "0.0.0.0(ANY)";
    IN_ADDR ia{};
    ia.S_un.S_addr = ipNet;
    char buf[32] = {};
    inet_ntop(AF_INET, &ia, buf, sizeof(buf));
    return buf[0] ? std::string(buf) : std::string("0.0.0.0");
}

static uint32_t DetectDefaultUdpLocalIp() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr);
    connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    sockaddr_in loc{};
    int len = sizeof(loc);
    uint32_t out = 0;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&loc), &len) == 0) {
        out = loc.sin_addr.s_addr;
    }
    closesocket(s);
    return out;
}

static std::vector<uint32_t> ListAlternativeIpv4Interfaces(uint32_t defaultIpNet) {
    std::vector<uint32_t> ips;
    ULONG sz = 16384;
    std::vector<uint8_t> buf(sz);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr, addrs, &sz);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, addrs, &sz);
    }
    if (rc != NO_ERROR) return ips;

    for (auto* aa = addrs; aa; aa = aa->Next) {
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* ua = aa->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            uint32_t ip = sin->sin_addr.s_addr;
            if (ip == 0 || ip == defaultIpNet) continue;
            uint32_t hostIp = ntohl(ip);
            if ((hostIp >> 24) == 127 || (hostIp >> 16) == 0xA9FEu) continue; // skip loopback/APIPA
            if (std::find(ips.begin(), ips.end(), ip) == ips.end()) {
                ips.push_back(ip);
            }
        }
    }
    return ips;
}

static uint32_t ProbeUdpRouteSample(const std::vector<CachedServerEntry>& targets, size_t maxSample,
                                    uint32_t bindIpNet, uint32_t gen, double invFreqMs, int* bindErrOut = nullptr) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return 0;
    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    DisableUdpConnReset(sock);

    if (bindIpNet != 0) {
        sockaddr_in bsin{};
        bsin.sin_family      = AF_INET;
        bsin.sin_addr.s_addr = bindIpNet;
        bsin.sin_port        = 0;
        if (bind(sock, reinterpret_cast<const sockaddr*>(&bsin), sizeof(bsin)) != 0) {
            if (bindErrOut) *bindErrOut = WSAGetLastError();
            closesocket(sock);
            return 0;
        }
    }

    size_t count = std::min(maxSample, targets.size());
    std::unordered_set<uint64_t> seen;
    LARGE_INTEGER t0{};
    QueryPerformanceCounter(&t0);

    size_t sentIdx = 0;
    uint8_t rxBuf[2048];
    uint32_t hits = 0;

    while (!g_pingStop.load(std::memory_order_relaxed) &&
           g_queryGen.load(std::memory_order_relaxed) == gen) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double elapsed = double(now.QuadPart - t0.QuadPart) * invFreqMs;

        // Paced ~250 pps (1 packet every ~4ms) so NAT/router cannot be the bottleneck
        while (sentIdx < count && elapsed >= double(sentIdx) * 3.5) {
            const auto& e = targets[sentIdx++];
            sockaddr_in sin{};
            sin.sin_family      = AF_INET;
            sin.sin_addr.s_addr = e.ipNet;
            sin.sin_port        = htons(e.portHost);
            sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                   0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
        }

        for (int spin = 0; spin < 64; ++spin) {
            sockaddr_in from{};
            int flen = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf),
                             0, reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 0) {
                int we = WSAGetLastError();
                if (we == WSAEWOULDBLOCK) break;
                if (we == WSAECONNRESET || we == WSAEMSGSIZE) continue;
                break;
            }
            if (n >= 9 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF) {
                uint64_t k = MakeAddrKey(from.sin_addr.s_addr, ntohs(from.sin_port));
                if (rxBuf[4] == 0x41) {
                    uint8_t q[29];
                    std::memcpy(q, kA2SQuery, 25);
                    std::memcpy(q + 25, rxBuf + 5, 4);
                    sendto(sock, reinterpret_cast<const char*>(q), sizeof(q),
                           0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                    if (seen.insert(k).second) ++hits;
                } else if (rxBuf[4] == 0x49) {
                    if (seen.insert(k).second) ++hits;
                }
            }
        }

        // Fast routes finish early. A congested tunnel can take >320 ms even
        // for the first challenge, especially after a network change.
        if (sentIdx >= count && (hits >= count || elapsed >= 1000.0 ||
            (elapsed >= 320.0 && hits >= 8))) break;
        WSAPOLLFD pfd{sock, POLLRDNORM, 0};
        WSAPoll(&pfd, 1, 2);
    }

    closesocket(sock);
    return hits;
}

static std::mutex g_routeCacheMtx;
static uint32_t   g_cachedBindIpNet = 0;
static uint32_t   g_cachedPps       = 3500;
static uint64_t   g_cachedRouteTick = 0;
static bool       g_cachedUseHelper = false;

// ---------------------------------------------------------------------------
// Split-Tunnel VPN Helper Client (gmodturbo_probe.exe)
//   When gmod.exe is excluded from VPN while Steam/system use VPN, UDP A2S
//   from gmod.exe fails (ISP/DPI drop). Launching gmodturbo_probe.exe routes
//   A2S_INFO queries through the system VPN tunnel cleanly.
// ---------------------------------------------------------------------------
static std::mutex              g_helperMtx;
static std::mutex              g_helperWriteMtx;
static HANDLE                  g_helperProc  = nullptr;
static HANDLE                  g_helperInWr  = INVALID_HANDLE_VALUE;
static HANDLE                  g_helperOutRd = INVALID_HANDLE_VALUE;
static ProcessStorage<std::thread> g_helperThreadStorage;
static auto& g_helperThread = g_helperThreadStorage.get();
static std::atomic<bool>       g_helperAlive{false};
static std::atomic<bool>       g_useHelperProbe{false};

static std::mutex              g_helperSyncMtx;
static std::condition_variable g_helperCv;
static uint32_t                g_helperSampleGen   = 0;
static bool                    g_helperSampleDone  = false;
static uint32_t                g_helperSampleHits  = 0;
static uint32_t                g_helperSweepGen    = 0;
static bool                    g_helperSweepDone   = false;
static uint32_t                g_helperSweepGot    = 0;
static uint32_t                g_helperSweepSent   = 0;
static std::atomic<bool>       g_helperIsPrewarm{false};
static std::vector<ParsedServer> g_helperPrewarmBuf;
static uint32_t                g_helperAddrGen     = 0;
static bool                    g_helperAddrDone    = false;

static void CloseHelperHandlesLocked() {
    if (g_helperInWr != INVALID_HANDLE_VALUE) {
        CloseHandle(g_helperInWr);
        g_helperInWr = INVALID_HANDLE_VALUE;
    }
    if (g_helperOutRd != INVALID_HANDLE_VALUE) {
        CloseHandle(g_helperOutRd);
        g_helperOutRd = INVALID_HANDLE_VALUE;
    }
    if (g_helperProc) {
        CloseHandle(g_helperProc);
        g_helperProc = nullptr;
    }
}

static bool SendHelperCmd(uint16_t type, uint32_t gen, const void* payload, uint32_t payloadBytes) {
    if (!g_helperAlive.load(std::memory_order_acquire)) return false;
    ProbeMsgHdr hdr{};
    hdr.magic        = kProbePipeMagic;
    hdr.type         = type;
    hdr.reserved     = 0;
    hdr.gen          = gen;
    hdr.payloadBytes = payloadBytes;

    std::lock_guard<std::mutex> lk(g_helperWriteMtx);
    if (g_helperInWr == INVALID_HANDLE_VALUE) return false;
    if (!WriteExactHandle(g_helperInWr, &hdr, sizeof(hdr))) return false;
    if (payloadBytes > 0 && payload) {
        if (!WriteExactHandle(g_helperInWr, payload, payloadBytes)) return false;
    }
    return true;
}

static void HelperReaderProc(HANDLE hOutRd) {
    std::vector<uint8_t> payload;
    while (true) {
        ProbeMsgHdr hdr{};
        if (!ReadExactHandle(hOutRd, &hdr, sizeof(hdr))) break;
        if (hdr.magic != kProbePipeMagic || hdr.payloadBytes > 16 * 1024 * 1024) break;
        payload.resize(hdr.payloadBytes);
        if (hdr.payloadBytes > 0) {
            if (!ReadExactHandle(hOutRd, payload.data(), hdr.payloadBytes)) break;
        }

        switch (hdr.type) {
            case PROBE_EVT_SAMPLE_RES: {
                if (payload.size() >= sizeof(ProbeSampleRes)) {
                    ProbeSampleRes res{};
                    std::memcpy(&res, payload.data(), sizeof(res));
                    std::lock_guard<std::mutex> lk(g_helperSyncMtx);
                    if (hdr.gen == g_helperSampleGen) {
                        g_helperSampleHits = res.hits;
                        g_helperSampleDone = true;
                        g_helperCv.notify_all();
                    }
                }
                break;
            }
            case PROBE_EVT_SERVER: {
                ParsedServer srv{};
                if (DeserializeParsedServer(payload.data(), payload.size(), srv)) {
                    if (hdr.gen == g_queryGen.load(std::memory_order_acquire)) {
                        if (g_helperIsPrewarm) {
                            std::lock_guard<std::mutex> lk(g_helperSyncMtx);
                            g_helperPrewarmBuf.push_back(std::move(srv));
                        } else {
                            std::lock_guard<std::mutex> lk(g_srvMtx);
                            uint64_t qKey = srv.queryKey;
                            KnownServerInfo info{
                                static_cast<uint16_t>(std::clamp(srv.players, 0, 65535)),
                                srv.catMask ? srv.catMask : uint16_t(CAT_INTERNET),
                                srv.gamePort
                            };
                            auto it = g_knownServers.find(qKey);
                            if (it != g_knownServers.end()) {
                                it->second.lastPlayers = info.lastPlayers;
                                it->second.catMask    |= info.catMask;
                                if (info.gamePort) it->second.gamePort = info.gamePort;
                            } else {
                                g_knownServers[qKey] = info;
                            }
                            if (info.gamePort) {
                                g_gameToQueryKey[MakeAddrKey(srv.ipNet, info.gamePort)] = qKey;
                            }
                            g_stats.servers_fast_loaded.fetch_add(1, std::memory_order_relaxed);
                            g_readyQueue.push_back(std::move(srv));
                            g_cacheDirty = true;
                        }
                    }
                }
                break;
            }
            case PROBE_EVT_SWEEP_DONE: {
                if (payload.size() >= sizeof(ProbeSweepDone)) {
                    ProbeSweepDone done{};
                    std::memcpy(&done, payload.data(), sizeof(done));
                    std::lock_guard<std::mutex> lk(g_helperSyncMtx);
                    if (hdr.gen == g_helperSweepGen) {
                        g_helperSweepGot  = done.got;
                        g_helperSweepSent = done.sent;
                        g_helperSweepDone = true;
                        g_helperCv.notify_all();
                    }
                }
                break;
            }
            case PROBE_EVT_ADDR_SERVER: {
                ParsedServer srv{};
                if (DeserializeParsedServer(payload.data(), payload.size(), srv)) {
                    std::lock_guard<std::mutex> lk(g_probeMtx);
                    if (g_probeGen.load(std::memory_order_relaxed) == hdr.gen) {
                        g_probeResults.push_back(std::move(srv));
                        g_probeHasUpdate = true;
                    }
                }
                break;
            }
            case PROBE_EVT_ADDR_DONE: {
                {
                    std::lock_guard<std::mutex> lk(g_probeMtx);
                    if (g_probeGen.load(std::memory_order_relaxed) == hdr.gen) {
                        g_probeFinished  = true;
                        g_probeHasUpdate = true;
                    }
                }
                std::lock_guard<std::mutex> lk(g_helperSyncMtx);
                if (hdr.gen == g_helperAddrGen) {
                    g_helperAddrDone = true;
                    g_helperCv.notify_all();
                }
                break;
            }
        }
    }

    g_helperAlive.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_helperSyncMtx);
    g_helperSampleDone = true;
    g_helperSweepDone  = true;
    g_helperAddrDone   = true;
    g_helperCv.notify_all();
}

static bool EnsureHelperStarted() {
    if (g_cfg.server_browser_game_route_only) return false;
    if (g_helperAlive.load(std::memory_order_acquire)) return true;

    std::lock_guard<std::mutex> lk(g_helperMtx);
    if (g_helperAlive.load(std::memory_order_acquire)) return true;

    if (g_helperThread.joinable()) g_helperThread.join();
    {
        std::lock_guard<std::mutex> wlk(g_helperWriteMtx);
        CloseHelperHandlesLocked();
    }

    std::wstring exePath(g_moduleDir);
    exePath += L"\\gmodturbo_probe.exe";
    if (GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE hInRd = INVALID_HANDLE_VALUE, hInWr = INVALID_HANDLE_VALUE;
    HANDLE hOutRd = INVALID_HANDLE_VALUE, hOutWr = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&hInRd, &hInWr, &sa, 256 * 1024) ||
        !CreatePipe(&hOutRd, &hOutWr, &sa, 1024 * 1024)) {
        if (hInRd != INVALID_HANDLE_VALUE) CloseHandle(hInRd);
        if (hInWr != INVALID_HANDLE_VALUE) CloseHandle(hInWr);
        if (hOutRd != INVALID_HANDLE_VALUE) CloseHandle(hOutRd);
        if (hOutWr != INVALID_HANDLE_VALUE) CloseHandle(hOutWr);
        return false;
    }
    SetHandleInformation(hInWr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(hOutRd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput   = hInRd;
    si.hStdOutput  = hOutWr;
    si.hStdError   = hOutWr;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exePath.c_str(), nullptr, nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                             nullptr, g_moduleDir, &si, &pi);
    CloseHandle(hInRd);
    CloseHandle(hOutWr);

    if (!ok) {
        CloseHandle(hInWr);
        CloseHandle(hOutRd);
        TurboLog("ServerBrowserTurbo: Failed to launch %ls (err=%lu)", exePath.c_str(), GetLastError());
        return false;
    }

    CloseHandle(pi.hThread);
    {
        std::lock_guard<std::mutex> wlk(g_helperWriteMtx);
        g_helperProc  = pi.hProcess;
        g_helperInWr  = hInWr;
        g_helperOutRd = hOutRd;
    }
    g_helperAlive.store(true, std::memory_order_release);
    g_helperThread = std::thread(HelperReaderProc, hOutRd);
    TurboLog("ServerBrowserTurbo: Launched VPN-routed probe helper (%ls, pid=%lu)", exePath.c_str(), pi.dwProcessId);
    return true;
}

static uint32_t ProbeHelperSample(const std::vector<CachedServerEntry>& targets, size_t maxSample, uint32_t gen) {
    if (!EnsureHelperStarted()) return 0;
    size_t cnt = std::min(maxSample, targets.size());
    if (cnt == 0) return 0;

    {
        std::lock_guard<std::mutex> lk(g_helperSyncMtx);
        g_helperSampleGen  = gen;
        g_helperSampleDone = false;
        g_helperSampleHits = 0;
    }

    if (!SendHelperCmd(PROBE_CMD_SAMPLE, gen, targets.data(), static_cast<uint32_t>(cnt * sizeof(CachedServerEntry)))) {
        return 0;
    }

    uint64_t deadline = GetTickCount64() + 750ULL;
    std::unique_lock<std::mutex> lk(g_helperSyncMtx);
    while (!g_helperSampleDone && g_helperAlive.load(std::memory_order_acquire) &&
           !g_pingStop.load(std::memory_order_relaxed) &&
           g_queryGen.load(std::memory_order_relaxed) == gen) {
        uint64_t now = GetTickCount64();
        if (now >= deadline) break;
        g_helperCv.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(40ULL, deadline - now)));
    }
    return g_helperSampleDone ? g_helperSampleHits : 0;
}

static void RunHelperSweep(const std::vector<CachedServerEntry>& targets, uint32_t gen,
                           uint16_t queryCat, bool isPrewarm, bool lanBcast, uint32_t workersN, uint32_t pps) {
    if (!EnsureHelperStarted()) return;

    {
        std::lock_guard<std::mutex> lk(g_helperSyncMtx);
        g_helperSweepGen  = gen;
        g_helperSweepDone = false;
        g_helperSweepGot  = 0;
        g_helperSweepSent = 0;
        g_helperIsPrewarm = isPrewarm;
        g_helperPrewarmBuf.clear();
    }

    ProbeSweepHeader sh{};
    sh.pps      = pps;
    sh.workers  = workersN;
    sh.queryCat = queryCat;
    sh.flags    = lanBcast ? 1 : 0;

    std::vector<uint8_t> msg(sizeof(sh) + targets.size() * sizeof(CachedServerEntry));
    std::memcpy(msg.data(), &sh, sizeof(sh));
    if (!targets.empty()) {
        std::memcpy(msg.data() + sizeof(sh), targets.data(), targets.size() * sizeof(CachedServerEntry));
    }

    if (!SendHelperCmd(PROBE_CMD_SWEEP, gen, msg.data(), static_cast<uint32_t>(msg.size()))) {
        return;
    }

    std::unique_lock<std::mutex> lk(g_helperSyncMtx);
    while (!g_helperSweepDone && g_helperAlive.load(std::memory_order_acquire) &&
           !g_pingStop.load(std::memory_order_relaxed) &&
           g_queryGen.load(std::memory_order_relaxed) == gen) {
        g_helperCv.wait_for(lk, std::chrono::milliseconds(50));
    }

    if (!g_helperSweepDone) {
        SendHelperCmd(PROBE_CMD_STOP, gen, nullptr, 0);
    }

    if (isPrewarm && !g_helperPrewarmBuf.empty()) {
        std::lock_guard<std::mutex> slk(g_srvMtx);
        g_prewarmSnap = std::move(g_helperPrewarmBuf);
        g_prewarmTime = GetTickCount64();
    }
    g_helperPrewarmBuf.clear();
}

static void ShutdownHelper() {
    std::lock_guard<std::mutex> lifecycle(g_helperMtx);
    if (g_helperAlive.load(std::memory_order_acquire)) {
        SendHelperCmd(PROBE_CMD_QUIT, 0, nullptr, 0);
    }
    {
        std::lock_guard<std::mutex> wlk(g_helperWriteMtx);
        CloseHelperHandlesLocked();
    }
    if (g_helperThread.joinable()) g_helperThread.join();
}

static uint32_t ResolveWorkerCount(size_t targetCount, bool isLan) {
    if (isLan && targetCount <= 32) return 2;
    uint32_t want = (g_cfg.server_browser_threads > 0)
        ? static_cast<uint32_t>(std::clamp(g_cfg.server_browser_threads, 1, 16))
        : static_cast<uint32_t>(std::clamp<unsigned int>(std::thread::hardware_concurrency(), 6u, 8u));
    size_t maxUseful = std::max<size_t>(1, (targetCount + 7) / 8);
    return static_cast<uint32_t>(std::min<size_t>(want, maxUseful));
}

static void FlushWorkerBatch(SweepContext& ctx, std::vector<ParsedServer>& batch,
                             std::vector<std::pair<uint64_t, KnownServerInfo>>& updates) {
    if (batch.empty()) return;
    if (ctx.isPrewarm) {
        std::lock_guard<std::mutex> lk(ctx.snapMtx);
        for (auto& s : batch) ctx.prewarmResults.push_back(std::move(s));
    } else {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        for (const auto& u : updates) {
            auto it = g_knownServers.find(u.first);
            if (it != g_knownServers.end()) {
                it->second.lastPlayers = u.second.lastPlayers;
                it->second.catMask    |= u.second.catMask;
                if (u.second.gamePort) it->second.gamePort = u.second.gamePort;
            } else {
                g_knownServers[u.first] = u.second;
            }
            if (u.second.gamePort) {
                uint32_t ipNet = static_cast<uint32_t>(u.first >> 16);
                g_gameToQueryKey[MakeAddrKey(ipNet, u.second.gamePort)] = u.first;
            }
        }
        g_stats.servers_fast_loaded.fetch_add(batch.size(), std::memory_order_relaxed);
        for (auto& s : batch) {
            g_readyQueue.push_back(std::move(s));
        }
        g_cacheDirty = true;
    }
    batch.clear();
    updates.clear();
}

static void UdpWorkerProc(SweepContext* ctx, uint32_t workerId) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return;

    u_long nonBlock = 1;
    ioctlsocket(sock, FIONBIO, &nonBlock);
    DisableUdpConnReset(sock);
    if (ctx->bindIpNet != 0) {
        sockaddr_in bsin{};
        bsin.sin_family      = AF_INET;
        bsin.sin_addr.s_addr = ctx->bindIpNet;
        bsin.sin_port        = 0;
        bind(sock, reinterpret_cast<const sockaddr*>(&bsin), sizeof(bsin));
    }
    int bufSz = 4 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));
    if (ctx->lanBcast && workerId == 0) {
        BOOL bcast = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    }

    static constexpr size_t kMaxInFlightPerWorker = 160;
    static constexpr size_t kChunkSize            = 8;
    const double kRetryAfterMs = ctx->bindIpNet ? 450.0 : 200.0;
    const double kTimeoutMs = ctx->bindIpNet ? 1800.0 : 640.0;

    std::unordered_map<uint64_t, InFlightQuery> inFlight;
    inFlight.reserve(kMaxInFlightPerWorker * 2);
    std::unordered_set<uint64_t> doneSet;
    doneSet.reserve(512);

    std::vector<ParsedServer> localBatch;
    localBatch.reserve(32);
    std::vector<std::pair<uint64_t, KnownServerInfo>> localUpdates;
    localUpdates.reserve(32);

    // Worker-local send queue so global PPS pacing NEVER stalls recvfrom!
    std::vector<CachedServerEntry> staged;
    staged.reserve(kChunkSize);
    size_t stagedPos = 0;

    LARGE_INTEGER lastFlush{};
    QueryPerformanceCounter(&lastFlush);

    // Optional instant LAN subnet broadcast on Worker 0
    if (ctx->lanBcast && workerId == 0) {
        for (uint16_t p = 27015; p <= 27025; ++p) {
            sockaddr_in bsin{};
            bsin.sin_family      = AF_INET;
            bsin.sin_addr.s_addr = INADDR_BROADCAST;
            bsin.sin_port        = htons(p);
            sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                   0, reinterpret_cast<const sockaddr*>(&bsin), sizeof(bsin));
            bsin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                   0, reinterpret_cast<const sockaddr*>(&bsin), sizeof(bsin));
        }
    }

    auto tryClaimPaceSlot = [&](int64_t nowTick) -> bool {
        if (ctx->ticksPerPkt <= 0) return true;
        int64_t cur = ctx->nextPaceTick.load(std::memory_order_relaxed);
        if (nowTick < cur) return false;
        int64_t next = nowTick + ctx->ticksPerPkt;
        return ctx->nextPaceTick.compare_exchange_strong(cur, next, std::memory_order_relaxed);
    };

    uint8_t rxBuf[2048];
    bool noMoreGlobalWork = false;
    LARGE_INTEGER lanTailStart{};
    if (ctx->lanBcast && workerId == 0) {
        QueryPerformanceCounter(&lanTailStart);
    }

    while (!g_pingStop.load(std::memory_order_relaxed) &&
           g_queryGen.load(std::memory_order_relaxed) == ctx->gen) {

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        // 1. Steal next work chunk if staged queue is empty and in-flight window has headroom
        if (stagedPos >= staged.size() && !noMoreGlobalWork && inFlight.size() < kMaxInFlightPerWorker) {
            staged.clear();
            stagedPos = 0;
            size_t start = ctx->nextIdx.fetch_add(kChunkSize, std::memory_order_relaxed);
            if (start >= ctx->targets.size()) {
                noMoreGlobalWork = true;
            } else {
                size_t end = std::min(ctx->targets.size(), start + kChunkSize);
                staged.assign(ctx->targets.begin() + start, ctx->targets.begin() + end);
            }
        }

        // Dispatch paced packets from staged without blocking receive loop
        while (stagedPos < staged.size() && inFlight.size() < kMaxInFlightPerWorker) {
            QueryPerformanceCounter(&now);
            if (!tryClaimPaceSlot(now.QuadPart)) break;

            const auto& e = staged[stagedPos++];
            uint64_t key = MakeAddrKey(e.ipNet, e.portHost);
            sockaddr_in sin{};
            sin.sin_family      = AF_INET;
            sin.sin_addr.s_addr = e.ipNet;
            sin.sin_port        = htons(e.portHost);
            int sent = sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                              0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
            if (sent > 0) {
                ctx->sentCount.fetch_add(1, std::memory_order_relaxed);
                inFlight[key] = InFlightQuery{key, e.ipNet, e.portHost, e.catMask, now, now, 0, 0, {}};
            } else {
                ctx->sendErrCount.fetch_add(1, std::memory_order_relaxed);
                ctx->lastSendErr.store(WSAGetLastError(), std::memory_order_relaxed);
            }
        }

        // 2. Drain ALL ready UDP responses non-blocking (never stop on WSAECONNRESET!)
        for (int spin = 0; spin < 512; ++spin) {
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf),
                             0, reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n < 0) {
                int wsaErr = WSAGetLastError();
                if (wsaErr == WSAEWOULDBLOCK) break;
                if (wsaErr == WSAECONNRESET) {
                    ctx->connResetRx.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (wsaErr == WSAEMSGSIZE) {
                    ctx->otherRx.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                break;
            }
            if (n == 0) continue;

            uint32_t ipNet    = from.sin_addr.s_addr;
            uint16_t portHost = ntohs(from.sin_port);
            uint64_t key      = MakeAddrKey(ipNet, portHost);

            // Handle Valve S2C_CHALLENGE (0x41) -> immediate 4-byte challenge reply
            if (n >= 9 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x41) {
                ctx->challRx.fetch_add(1, std::memory_order_relaxed);
                uint8_t qChall[29];
                std::memcpy(qChall, kA2SQuery, 25);
                std::memcpy(qChall + 25, rxBuf + 5, 4);
                LARGE_INTEGER tRe{};
                QueryPerformanceCounter(&tRe);
                auto it = inFlight.find(key);
                if (it != inFlight.end()) {
                    it->second.lastSend = tRe;
                    it->second.hasChall = 1;
                    std::memcpy(it->second.chall, rxBuf + 5, 4);
                } else if (ctx->lanBcast) {
                    InFlightQuery iq{key, ipNet, portHost, CAT_LAN, tRe, tRe, 0, 1, {}};
                    std::memcpy(iq.chall, rxBuf + 5, 4);
                    inFlight[key] = iq;
                }
                sendto(sock, reinterpret_cast<const char*>(qChall), sizeof(qChall),
                       0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                continue;
            }

            // Handle A2S_INFO (0x49)
            if (n >= 20 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x49) {
                if (!doneSet.insert(key).second) continue;
                ctx->ok49Rx.fetch_add(1, std::memory_order_relaxed);

                LARGE_INTEGER tRx{};
                QueryPerformanceCounter(&tRx);
                int pingMs = 15;
                uint16_t catMask = ctx->queryCat;
                auto it = inFlight.find(key);
                if (it != inFlight.end()) {
                    pingMs  = static_cast<int>(std::round(double(tRx.QuadPart - it->second.lastSend.QuadPart) * ctx->invFreqMs));
                    catMask = static_cast<uint16_t>(it->second.catMask | ctx->queryCat);
                    inFlight.erase(it);
                }

                ParsedServer srv{};
                if (ParseA2SInfoPacket(rxBuf, static_cast<size_t>(n), ipNet, portHost, pingMs, srv)) {
                    srv.catMask = catMask;
                    ctx->responded.fetch_add(1, std::memory_order_relaxed);
                    uint32_t dummyIp = 0; uint16_t parsedGamePort = portHost;
                    ParseIpPort(srv.address.c_str(), dummyIp, parsedGamePort);
                    localUpdates.emplace_back(key, KnownServerInfo{
                        static_cast<uint16_t>(std::clamp(srv.players, 0, 65535)),
                        catMask,
                        parsedGamePort ? parsedGamePort : portHost
                    });
                    localBatch.push_back(std::move(srv));
                } else {
                    ctx->parseFail.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }

            if (n >= 9 && rxBuf[0] == 0xFE && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF) {
                ctx->splitRx.fetch_add(1, std::memory_order_relaxed);
            } else {
                ctx->otherRx.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // 3. Flush ready servers in low-latency micro-batches
        QueryPerformanceCounter(&now);
        double sinceFlushMs = double(now.QuadPart - lastFlush.QuadPart) * ctx->invFreqMs;
        if (localBatch.size() >= 20 || (!localBatch.empty() && sinceFlushMs >= 12.0)) {
            FlushWorkerBatch(*ctx, localBatch, localUpdates);
            lastFlush = now;
        }

        // 4. Retry timed-out queries once (resending challenge if already received) & expire dead ones
        for (auto it = inFlight.begin(); it != inFlight.end(); ) {
            double totalElapsed = double(now.QuadPart - it->second.firstSend.QuadPart) * ctx->invFreqMs;
            double sinceLast    = double(now.QuadPart - it->second.lastSend.QuadPart) * ctx->invFreqMs;
            if (totalElapsed >= kTimeoutMs) {
                it = inFlight.erase(it);
                continue;
            }
            if (it->second.retries == 0 && sinceLast >= kRetryAfterMs) {
                sockaddr_in sin{};
                sin.sin_family      = AF_INET;
                sin.sin_addr.s_addr = it->second.ipNet;
                sin.sin_port        = htons(it->second.portHost);
                if (it->second.hasChall) {
                    uint8_t qChall[29];
                    std::memcpy(qChall, kA2SQuery, 25);
                    std::memcpy(qChall + 25, it->second.chall, 4);
                    sendto(sock, reinterpret_cast<const char*>(qChall), sizeof(qChall),
                           0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
                } else {
                    sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                           0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
                }
                it->second.retries  = 1;
                it->second.lastSend = now;
            }
            ++it;
        }

        // Exit immediately once all chunks dispatched and in-flight drained (+200ms broadcast listen for LAN worker 0)
        if (noMoreGlobalWork && stagedPos >= staged.size() && inFlight.empty()) {
            if (!(ctx->lanBcast && workerId == 0 &&
                  double(now.QuadPart - lanTailStart.QuadPart) * ctx->invFreqMs < 220.0)) {
                break;
            }
        }

        WSAPOLLFD pfd{};
        pfd.fd     = sock;
        pfd.events = POLLRDNORM;
        WSAPoll(&pfd, 1, (stagedPos < staged.size() && inFlight.size() < kMaxInFlightPerWorker) ? 0 : 1);
    }

    FlushWorkerBatch(*ctx, localBatch, localUpdates);
    closesocket(sock);
}

static std::vector<CachedServerEntry> BuildRouteProbeSample(const std::vector<CachedServerEntry>& targets,
                                                          size_t maxSample, size_t startOffset = 0) {
    std::vector<CachedServerEntry> sample;
    if (targets.empty() || startOffset >= targets.size() || maxSample == 0) return sample;
    size_t avail = targets.size() - startOffset;
    if (avail <= maxSample) {
        sample.assign(targets.begin() + startOffset, targets.end());
        return sample;
    }
    sample.reserve(maxSample);
    size_t headCount = std::min<size_t>(10, maxSample / 3);
    for (size_t i = 0; i < headCount; ++i) {
        sample.push_back(targets[startOffset + i]);
    }
    size_t tailNeed = maxSample - headCount;
    size_t tailBegin = startOffset + headCount;
    size_t tailAvail = targets.size() - tailBegin;
    for (size_t i = 0; i < tailNeed; ++i) {
        size_t idx = tailBegin + (i * tailAvail) / tailNeed;
        sample.push_back(targets[idx]);
    }
    return sample;
}

static void RunSweepCoordinator(std::vector<CachedServerEntry> targets, uint32_t gen,
                                uint16_t queryCat, bool isPrewarm, bool lanBcast) {
    EnsureWsaInit();

    LARGE_INTEGER freq{}, tStart{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);

    SweepContext ctx;
    ctx.targets      = std::move(targets);
    ctx.gen          = gen;
    ctx.queryCat     = queryCat;
    ctx.isPrewarm    = isPrewarm;
    ctx.lanBcast     = lanBcast;
    ctx.invFreqMs    = 1000.0 / double(freq.QuadPart);

    uint32_t chosenBindIp = 0;
    uint32_t chosenPps    = 3500;
    bool     useHelper    = false;
    if (g_cfg.server_browser_game_route_only) {
        // Respect app-based routing. Never probe or retry via a separate process.
        chosenPps = lanBcast ? 3500 : 350;
        TurboLog("ServerBrowserTurbo: GameRouteOnly, default=%s, helper disabled",
                 IpNetToStr(DetectDefaultUdpLocalIp()).c_str());
    } else if (!lanBcast && ctx.targets.size() >= 32) {
        bool haveCachedRoute = false;
        {
            std::lock_guard<std::mutex> lk(g_routeCacheMtx);
            if (g_cachedRouteTick > 0 && (GetTickCount64() - g_cachedRouteTick) < 60000ULL) {
                chosenBindIp = g_cachedBindIpNet;
                chosenPps    = g_cachedPps;
                useHelper    = g_cachedUseHelper;
                haveCachedRoute = true;
            }
        }
        if (!haveCachedRoute) {
            auto probeSample = BuildRouteProbeSample(ctx.targets, 32, 0);

            // Launch gmodturbo_probe.exe route check in parallel so split-tunnel VPN vs direct ISP
            // are measured across the SAME representative strided sample with zero extra wait time!
            uint32_t helperHits = 0;
            std::thread helperProbeThread([&]() {
                helperHits = ProbeHelperSample(probeSample, probeSample.size(), gen);
            });

            uint32_t defIp   = DetectDefaultUdpLocalIp();
            uint32_t defHits = ProbeUdpRouteSample(probeSample, probeSample.size(), 0, gen, ctx.invFreqMs);
            uint32_t bestBind = 0;
            uint32_t bestHits = defHits;
            std::string altSummary = "none";

            if (defHits < 8) {
                // Explicit binding can succeed even on the default adapter
                // when Windows sends unbound sockets through a different route.
                auto alts = ListAlternativeIpv4Interfaces(0);
                std::vector<uint32_t> hits(alts.size());
                std::vector<int> errors(alts.size());
                std::vector<std::jthread> probes;
                const size_t workers = std::min<size_t>(4, alts.size());
                for (size_t w = 0; w < workers; ++w) {
                    probes.emplace_back([&, w]() {
                        for (size_t i = w; i < alts.size(); i += workers)
                            hits[i] = ProbeUdpRouteSample(probeSample, probeSample.size(),
                                alts[i], gen, ctx.invFreqMs, &errors[i]);
                    });
                }
                for (auto& probe : probes) probe.join();
                for (size_t i = 0; i < alts.size(); ++i) {
                    const auto altIp = alts[i], altHits = hits[i];
                    if (!i) altSummary.clear();
                    else altSummary += ",";
                    altSummary += IpNetToStr(altIp) + "(" + std::to_string(altHits) + "/" + std::to_string(probeSample.size());
                    if (errors[i]) altSummary += ",err=" + std::to_string(errors[i]);
                    altSummary += ")";
                    if (altHits > bestHits) {
                        bestHits = altHits;
                        bestBind = altIp;
                    }
                }
            }

            if (helperProbeThread.joinable()) helperProbeThread.join();

            if (helperHits > bestHits + 2 || (bestHits < 8 && helperHits > bestHits && helperHits >= 3)) {
                useHelper = true;
                bestHits  = helperHits;
                bestBind  = 0;
            }

            chosenBindIp = bestBind;
            if (useHelper || chosenBindIp != 0) {
                // Keep VPN/tun2socks UDP flow & packet rates in the sweet spot (400pps / 2W = ~2150/3000 cleanly without NAT choke)
                if (bestHits >= 12)      chosenPps = 400;
                else if (bestHits >= 5)  chosenPps = 280;
                else                     chosenPps = 200;
            } else {
                if (bestHits >= 12)      chosenPps = 3500;
                else if (bestHits >= 5)  chosenPps = 900;
                else                     chosenPps = 250;
            }

            g_useHelperProbe.store(useHelper, std::memory_order_release);

            TurboLog("ServerBrowserTurbo: Route probe (n=%zu) defIf=%s(%u) altIf=%s helper=%u -> %s pps=%u",
                     probeSample.size(), IpNetToStr(defIp).c_str(), defHits, altSummary.c_str(), helperHits,
                     useHelper ? "VPN-HELPER" : IpNetToStr(chosenBindIp).c_str(), chosenPps);

            if (bestHits >= 5 || useHelper) {
                std::lock_guard<std::mutex> lk(g_routeCacheMtx);
                g_cachedBindIpNet = chosenBindIp;
                g_cachedPps       = chosenPps;
                g_cachedUseHelper = useHelper;
                g_cachedRouteTick = GetTickCount64();
            }
        }
    }

    uint32_t workersN = useHelper ? std::min<uint32_t>(2u, std::max<uint32_t>(1u, static_cast<uint32_t>(ctx.targets.size())))
                                  : ResolveWorkerCount(ctx.targets.size(), lanBcast);
    g_stats.server_browser_workers.store(workersN, std::memory_order_relaxed);

    if (useHelper) {
        QueryPerformanceCounter(&tStart);
        RunHelperSweep(ctx.targets, gen, queryCat, isPrewarm, lanBcast, workersN, chosenPps);
        LARGE_INTEGER tEnd{};
        QueryPerformanceCounter(&tEnd);
        double totalMs = double(tEnd.QuadPart - tStart.QuadPart) * ctx.invFreqMs;
        g_stats.server_browser_last_ms.store(totalMs, std::memory_order_relaxed);

        uint32_t got  = g_helperSweepGot;
        uint32_t sent = g_helperSweepSent;
        if (!isPrewarm) {
            std::lock_guard<std::mutex> lk(g_srvMtx);
            SaveServerCacheLocked();
        }
        TurboLog("ServerBrowserTurbo: VPN-Helper (%uT) %s %u/%zu live servers in %.0f ms (sent=%u pps=%u).",
                 workersN, isPrewarm ? "pre-warmed" : "finished", got, ctx.targets.size(), totalMs, sent, chosenPps);
        return;
    }

    QueryPerformanceCounter(&tStart);
    ctx.bindIpNet = chosenBindIp;
    ctx.ticksPerPkt = std::max<int64_t>(1, freq.QuadPart / chosenPps);
    ctx.nextPaceTick.store(tStart.QuadPart, std::memory_order_relaxed);

    std::vector<std::thread> pool;
    pool.reserve(workersN);
    for (uint32_t w = 0; w < workersN; ++w) {
        pool.emplace_back(UdpWorkerProc, &ctx, w);
    }
    for (auto& t : pool) {
        if (t.joinable()) t.join();
    }

    LARGE_INTEGER tEnd{};
    QueryPerformanceCounter(&tEnd);
    double totalMs = double(tEnd.QuadPart - tStart.QuadPart) * ctx.invFreqMs;
    g_stats.server_browser_last_ms.store(totalMs, std::memory_order_relaxed);

    uint32_t got   = ctx.responded.load(std::memory_order_relaxed);
    uint32_t sent  = ctx.sentCount.load(std::memory_order_relaxed);
    uint32_t serr  = ctx.sendErrCount.load(std::memory_order_relaxed);
    int      lerr  = ctx.lastSendErr.load(std::memory_order_relaxed);
    uint32_t chall = ctx.challRx.load(std::memory_order_relaxed);
    uint32_t ok49  = ctx.ok49Rx.load(std::memory_order_relaxed);
    uint32_t pfail = ctx.parseFail.load(std::memory_order_relaxed);
    uint32_t split = ctx.splitRx.load(std::memory_order_relaxed);
    uint32_t rst   = ctx.connResetRx.load(std::memory_order_relaxed);

    if (isPrewarm) {
        if (!ctx.prewarmResults.empty()) {
            std::lock_guard<std::mutex> lk(g_srvMtx);
            g_prewarmSnap = std::move(ctx.prewarmResults);
            g_prewarmTime = GetTickCount64();
        }
        TurboLog("ServerBrowserTurbo: Multi-thread (%uT) pre-warmed %u/%zu live servers in %.0f ms (sent=%u err=%u/%d chall=%u ok49=%u fail=%u split=%u rst=%u bind=%s pps=%u).",
                 workersN, got, ctx.targets.size(), totalMs, sent, serr, lerr, chall, ok49, pfail, split, rst, IpNetToStr(chosenBindIp).c_str(), chosenPps);
    } else {
        {
            std::lock_guard<std::mutex> lk(g_srvMtx);
            SaveServerCacheLocked();
        }
        TurboLog("ServerBrowserTurbo: Multi-thread (%uT) A2S_INFO finished %u/%zu live servers in %.0f ms (sent=%u err=%u/%d chall=%u ok49=%u fail=%u split=%u rst=%u bind=%s pps=%u).",
                 workersN, got, ctx.targets.size(), totalMs, sent, serr, lerr, chall, ok49, pfail, split, rst, IpNetToStr(chosenBindIp).c_str(), chosenPps);

        // With split tunneling the game and SRCDS can see different adapters.
        // A broadcast-only LAN search has sent == 0 even when it ran normally.
        if (g_cfg.server_browser_game_route_only) return;
        if (lanBcast && got == 0 && !g_pingStop.load(std::memory_order_relaxed) &&
            g_queryGen.load(std::memory_order_acquire) == gen) {
            // Retry discovery without replaying stale addresses or changing Internet routing.
            TurboLog("ServerBrowserTurbo: Empty LAN search, retrying broadcast via helper.");
            // A split-tunnel adapter may receive unicast but no broadcasts.
            std::vector<CachedServerEntry> local;
            for (uint32_t ip : ListAlternativeIpv4Interfaces(0)) {
                for (uint16_t port = 27015; port <= 27025; ++port)
                    local.push_back({ip, port, 0, CAT_LAN, port});
            }
            RunHelperSweep(local, gen, queryCat, false, true, 2, 400);
            if (g_queryGen.load(std::memory_order_acquire) == gen) {
                std::lock_guard<std::mutex> lk(g_srvMtx);
                TurboLog("LAN: helper finished, local endpoints=%zu, queued=%zu", local.size(), g_readyQueue.size());
                SaveServerCacheLocked();
            }
        } else if (!lanBcast && sent >= 100 && got * 8 < sent) {
            {
                std::lock_guard<std::mutex> lk(g_routeCacheMtx);
                g_cachedRouteTick = 0;
            }
            if (!g_pingStop.load(std::memory_order_relaxed) &&
                g_queryGen.load(std::memory_order_relaxed) == gen) {
                auto fbSample = BuildRouteProbeSample(ctx.targets, 24, std::min<size_t>(48, ctx.targets.size() / 4));
                uint32_t fbHits = ProbeHelperSample(fbSample, fbSample.size(), gen);
                if (fbHits >= 4 && !g_pingStop.load(std::memory_order_relaxed) &&
                    g_queryGen.load(std::memory_order_relaxed) == gen) {
                    {
                        std::lock_guard<std::mutex> lk(g_routeCacheMtx);
                        g_cachedBindIpNet = 0;
                        g_cachedPps       = 400;
                        g_cachedUseHelper = true;
                        g_cachedRouteTick = GetTickCount64();
                    }
                    g_useHelperProbe.store(true, std::memory_order_release);
                    g_stats.server_browser_workers.store(2, std::memory_order_relaxed);
                    TurboLog("ServerBrowserTurbo: Direct route yielded only %u/%u — auto-switching to VPN-HELPER (probe=%u/%zu)!",
                             got, sent, fbHits, fbSample.size());
                    QueryPerformanceCounter(&tStart);
                    RunHelperSweep(ctx.targets, gen, queryCat, false, false, 2, 400);
                    QueryPerformanceCounter(&tEnd);
                    double fbMs = double(tEnd.QuadPart - tStart.QuadPart) * ctx.invFreqMs;
                    g_stats.server_browser_last_ms.store(totalMs + fbMs, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lk(g_srvMtx);
                        SaveServerCacheLocked();
                    }
                    TurboLog("ServerBrowserTurbo: VPN-HELPER fallback finished %u/%zu live servers in %.0f ms (pps=400).",
                             g_helperSweepGot, ctx.targets.size(), fbMs);
                }
            }
        }
    }
}

// Optional snapshot from scripts/local_lan.py. Never persist it in the Internet cache.
static bool ReadLocalServer(ParsedServer& out) {
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\GModTurbo_LocalA2S_v1");
    if (!mapping) return false;
    auto* view = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 4096));
    CloseHandle(mapping);
    if (!view) return false;
    uint8_t packet[4096];
    std::memcpy(packet, view, sizeof(packet));
    MemoryBarrier();
    const bool stable = std::memcmp(packet, view, 8) == 0;
    UnmapViewOfFile(view);
    uint64_t tick;
    uint32_t ip;
    uint16_t port, size;
    std::memcpy(&tick, packet, 8);
    std::memcpy(&ip, packet + 8, 4);
    std::memcpy(&port, packet + 12, 2);
    std::memcpy(&size, packet + 14, 2);
    if (!stable || !tick || GetTickCount64() - tick > 3500 || size > 4080 ||
        port < 27015 || port > 27025) return false;
    auto local = ListAlternativeIpv4Interfaces(0);
    if (ip != htonl(INADDR_LOOPBACK) && std::find(local.begin(), local.end(), ip) == local.end()) return false;
    if (!ParseA2SInfoPacket(packet + 16, size, ip, port, 1, out) || out.gamePort != port) return false;
    out.catMask = CAT_LAN;
    return true;
}

static std::mutex g_coordMutex;
static void LaunchPingJob(uint16_t queryCat, bool isPrewarm) {
    if (!g_cfg.enable_server_browser_turbo) return;
    std::lock_guard<std::mutex> coordinator(g_coordMutex);
    if (g_pingStop.load() || (isPrewarm && g_queryGen.load() != 0)) return;

    std::vector<CachedServerEntry> targets;
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        LoadServerCacheLocked();

        if (!isPrewarm) g_readyQueue.clear();

        std::unordered_set<uint64_t> alreadyServed;
        if (!isPrewarm && !g_prewarmSnap.empty() && (GetTickCount64() - g_prewarmTime) < 45000ULL) {
            size_t instantCount = 0;
            for (const auto& s : g_prewarmSnap) {
                if ((s.catMask & queryCat) != 0) {
                    g_readyQueue.push_back(s);
                    if (s.queryKey) alreadyServed.insert(s.queryKey);
                    ++instantCount;
                }
            }
            if (instantCount > 0) {
                g_stats.servers_fast_loaded.fetch_add(instantCount, std::memory_order_relaxed);
                TurboLog("ServerBrowserTurbo: Served %zu pre-warmed servers in 0 ms (cat=0x%X)!",
                         instantCount, unsigned(queryCat));
            }
        }

        targets.reserve(g_knownServers.size());
        for (const auto& kv : g_knownServers) {
            if ((kv.second.catMask & queryCat) == 0) continue;
            if (!isPrewarm && alreadyServed.count(kv.first)) continue;
            if (isPrewarm && g_cfg.server_browser_populated_first && kv.second.lastPlayers == 0 &&
                (kv.second.catMask & (CAT_FAVORITE | CAT_HISTORY)) == 0) {
                continue;
            }
            targets.push_back(CachedServerEntry{
                static_cast<uint32_t>(kv.first >> 16),
                static_cast<uint16_t>(kv.first & 0xFFFFu),
                kv.second.lastPlayers,
                kv.second.catMask,
                kv.second.gamePort
            });
        }

        std::sort(targets.begin(), targets.end(), [](const CachedServerEntry& a, const CachedServerEntry& b) {
            bool aPop = a.lastPlayers > 0;
            bool bPop = b.lastPlayers > 0;
            if (aPop != bPop) return aPop > bPop;
            return a.lastPlayers > b.lastPlayers;
        });

        size_t cap = isPrewarm ? 600 : kMaxCachedServers;
        if (targets.size() > cap) targets.resize(cap);
    }

    bool isLan = (queryCat == CAT_LAN);
    if (isLan) {
        ParsedServer localServer{};
        if (ReadLocalServer(localServer)) {
            TurboLog("LAN: fresh local SRCDS reply %s", localServer.address.c_str());
            std::lock_guard<std::mutex> lk(g_srvMtx);
            g_readyQueue.push_back(std::move(localServer));
        }
        std::unordered_set<uint64_t> known;
        for (const auto& t : targets) known.insert(MakeAddrKey(t.ipNet, t.portHost));
        for (uint32_t ip : ListAlternativeIpv4Interfaces(0)) {
            for (uint16_t port = 27015; port <= 27025; ++port)
                if (known.insert(MakeAddrKey(ip, port)).second)
                    targets.push_back({ip, port, 0, CAT_LAN, port});
        }
    }
    if (targets.empty() && !isLan) return;

    uint32_t gen = g_queryGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (g_coordThread.joinable()) {
        g_coordThread.join();
    }
    g_coordThread = std::thread(RunSweepCoordinator, std::move(targets), gen, queryCat, isPrewarm, isLan);
}

// ---------------------------------------------------------------------------
// Parallel IP / Multi-Port Probe Worker (FindServersAtAddress acceleration)
// ---------------------------------------------------------------------------
static void RunAddressProbeWorker(std::string inputStr, uint32_t probeGen) {
    EnsureWsaInit();
    while (!inputStr.empty() && (inputStr.back() == ' ' || inputStr.back() == '\t')) inputStr.pop_back();
    size_t lead = 0;
    while (lead < inputStr.size() && (inputStr[lead] == ' ' || inputStr[lead] == '\t')) ++lead;
    if (lead > 0) inputStr.erase(0, lead);
    if (inputStr.empty()) return;

    std::string host = inputStr;
    uint16_t explicitPort = 0;
    size_t colon = inputStr.find(':');
    if (colon != std::string::npos) {
        host = inputStr.substr(0, colon);
        int p = std::atoi(inputStr.substr(colon + 1).c_str());
        if (p > 0 && p <= 65535) explicitPort = static_cast<uint16_t>(p);
    }

    uint32_t ipNet = 0;
    IN_ADDR ia{};
    if (inet_pton(AF_INET, host.c_str(), &ia) == 1) {
        ipNet = ia.S_un.S_addr;
    } else {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
            auto* sin = reinterpret_cast<sockaddr_in*>(res->ai_addr);
            ipNet = sin->sin_addr.s_addr;
            freeaddrinfo(res);
        }
    }

    if (ipNet == 0) {
        std::lock_guard<std::mutex> lk(g_probeMtx);
        if (g_probeGen.load(std::memory_order_relaxed) == probeGen) {
            g_probeFinished  = true;
            g_probeHasUpdate = true;
        }
        return;
    }

    if (g_useHelperProbe.load(std::memory_order_acquire) && EnsureHelperStarted()) {
        {
            std::lock_guard<std::mutex> lk(g_helperSyncMtx);
            g_helperAddrGen  = probeGen;
            g_helperAddrDone = false;
        }
        ProbeAddrReq req{ipNet, explicitPort, 0};
        if (SendHelperCmd(PROBE_CMD_ADDR, probeGen, &req, sizeof(req))) {
            std::unique_lock<std::mutex> lk(g_helperSyncMtx);
            g_helperCv.wait_for(lk, std::chrono::milliseconds(900), [&]() {
                return g_helperAddrDone || !g_helperAlive.load(std::memory_order_acquire) ||
                       g_probeGen.load(std::memory_order_relaxed) != probeGen;
            });
            return;
        }
    }

    std::vector<uint16_t> ports;
    if (explicitPort > 0) {
        ports.push_back(explicitPort);
    } else {
        for (uint16_t i = 0; i <= 5; ++i) {
            ports.push_back(static_cast<uint16_t>(27015 + i));
            ports.push_back(static_cast<uint16_t>(26900 + i));
        }
    }

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return;
    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    DisableUdpConnReset(sock);

    LARGE_INTEGER freq{}, tStart{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);
    double invFreqMs = 1000.0 / double(freq.QuadPart);

    std::unordered_map<uint16_t, LARGE_INTEGER> sentAt;
    std::unordered_set<uint16_t> donePorts;
    auto sendProbeAll = [&]() {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        for (uint16_t p : ports) {
            if (donePorts.count(p)) continue;
            sockaddr_in sin{};
            sin.sin_family      = AF_INET;
            sin.sin_addr.s_addr = ipNet;
            sin.sin_port        = htons(p);
            sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                   0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
            sentAt[p] = now;
        }
    };

    sendProbeAll();
    bool retried = false;
    uint8_t rxBuf[2048];

    while (g_probeGen.load(std::memory_order_relaxed) == probeGen) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double elapsedMs = double(now.QuadPart - tStart.QuadPart) * invFreqMs;
        if (!retried && elapsedMs >= 160.0) {
            retried = true;
            sendProbeAll();
        }
        if (elapsedMs >= 520.0 || donePorts.size() >= ports.size()) break;

        for (int spin = 0; spin < 64; ++spin) {
            sockaddr_in from{};
            int flen = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf),
                             0, reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 0) {
                int werr = WSAGetLastError();
                if (werr == WSAEWOULDBLOCK) break;
                if (werr == WSAECONNRESET || werr == WSAEMSGSIZE) continue;
                break;
            }
            if (n == 0) continue;
            uint16_t p = ntohs(from.sin_port);

            if (n >= 9 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x41) {
                uint8_t qChall[29];
                std::memcpy(qChall, kA2SQuery, 25);
                std::memcpy(qChall + 25, rxBuf + 5, 4);
                LARGE_INTEGER tRe{};
                QueryPerformanceCounter(&tRe);
                sentAt[p] = tRe;
                sendto(sock, reinterpret_cast<const char*>(qChall), sizeof(qChall),
                       0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                continue;
            }
            if (n >= 20 && rxBuf[0] == 0xFF && rxBuf[1] == 0xFF && rxBuf[2] == 0xFF && rxBuf[3] == 0xFF && rxBuf[4] == 0x49) {
                if (!donePorts.insert(p).second) continue;
                LARGE_INTEGER tRx{};
                QueryPerformanceCounter(&tRx);
                int pingMs = 15;
                auto it = sentAt.find(p);
                if (it != sentAt.end()) {
                    pingMs = static_cast<int>(std::round(double(tRx.QuadPart - it->second.QuadPart) * invFreqMs));
                }
                ParsedServer srv{};
                if (ParseA2SInfoPacket(rxBuf, static_cast<size_t>(n), from.sin_addr.s_addr, p, pingMs, srv)) {
                    std::lock_guard<std::mutex> lk(g_probeMtx);
                    if (g_probeGen.load(std::memory_order_relaxed) == probeGen) {
                        g_probeResults.push_back(std::move(srv));
                        g_probeHasUpdate = true;
                    }
                }
            }
        }

        WSAPOLLFD pfd{};
        pfd.fd     = sock;
        pfd.events = POLLRDNORM;
        WSAPoll(&pfd, 1, 5);
    }

    closesocket(sock);

    std::lock_guard<std::mutex> lk(g_probeMtx);
    if (g_probeGen.load(std::memory_order_relaxed) == probeGen) {
        g_probeFinished  = true;
        g_probeHasUpdate = true;
    }
}

// ---------------------------------------------------------------------------
// SteamMatchMakingServers002::RequestInternetServerList Hook (vt[0])
//   - Warm cache (>= 500 servers): keeps Steam unfiltered so empty/niche servers
//     are NEVER hidden while our multi-thread UDP loads populated ones in 0.2s!
//   - Cold cache (< 500 servers) & PopulatedFirst=1: Phase 1 queries empty=1
//     for fast populated discovery, Phase 2 ("__gt_all") queries unfiltered!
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
    if (g_cfg.enable_server_browser_turbo && iApp == 4000 && ppFilters && nFilters > 0 && nFilters < 16) {
        // Detect internal Phase-2 sentinel ("gamedir" == "__gt_all") and restore "garrysmod" without adding empty=1
        bool stripPhase2 = false;
        bool hasEmptyFilter = false;
        MatchMakingKeyValuePair_t patchedGameDir{};
        MatchMakingKeyValuePair_t* cleanPtrs[17];
        uint32_t cleanN = 0;

        for (uint32_t i = 0; i < nFilters; ++i) {
            if (!ppFilters[i]) continue;
            if (_stricmp(ppFilters[i]->m_szKey, "gamedir") == 0 &&
                std::strcmp(ppFilters[i]->m_szValue, "__gt_all") == 0) {
                std::strcpy(patchedGameDir.m_szKey, "gamedir");
                std::strcpy(patchedGameDir.m_szValue, "garrysmod");
                cleanPtrs[cleanN++] = &patchedGameDir;
                stripPhase2 = true;
                continue;
            }
            if (_stricmp(ppFilters[i]->m_szKey, "empty") == 0) {
                hasEmptyFilter = true;
            }
            cleanPtrs[cleanN++] = ppFilters[i];
        }

        if (stripPhase2) {
            return g_origReqInternet(self, iApp, cleanPtrs, cleanN, pResp);
        }

        size_t knownCount = 0;
        {
            std::lock_guard<std::mutex> lk(g_srvMtx);
            LoadServerCacheLocked();
            knownCount = g_knownServers.size();
        }

        if (g_cfg.server_browser_populated_first && !hasEmptyFilter && knownCount < 500) {
            MatchMakingKeyValuePair_t emptyPair{};
            std::strcpy(emptyPair.m_szKey, "empty");
            std::strcpy(emptyPair.m_szValue, "1");
            cleanPtrs[cleanN] = &emptyPair;
            TurboLog("ServerBrowserTurbo: Cold cache (%zu) — Phase 1 empty=1 filter injected.", knownCount);
            return g_origReqInternet(self, iApp, cleanPtrs, cleanN + 1, pResp);
        }
    }
    return g_origReqInternet(self, iApp, ppFilters, nFilters, pResp);
}

// ---------------------------------------------------------------------------
// Menu Lua (stateType == 2) + Chromium JS Batching Bridge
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
using FnLuaToBoolean    = int         (*)(void* L, int idx);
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
static FnLuaToBoolean    l_toboolean    = nullptr;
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
    l_toboolean    = reinterpret_cast<FnLuaToBoolean>   (GetProcAddress(hLua, "lua_toboolean"));
    l_type         = reinterpret_cast<FnLuaType>        (GetProcAddress(hLua, "lua_type"));
    l_loadstring   = reinterpret_cast<FnLuaLoadString>  (GetProcAddress(hLua, "luaL_loadstring"));
    l_pcall        = reinterpret_cast<FnLuaPCall>       (GetProcAddress(hLua, "lua_pcall"));
    l_gettop       = reinterpret_cast<FnLuaGetTop>      (GetProcAddress(hLua, "lua_gettop"));
    l_settop       = reinterpret_cast<FnLuaSetTop>      (GetProcAddress(hLua, "lua_settop"));
    return l_getfield && l_setfield && l_pushcclosure && l_pushstring && l_pushinteger &&
           l_pushboolean && l_createtable && l_rawseti && l_tolstring && l_tointeger &&
           l_toboolean && l_type && l_loadstring && l_pcall && l_gettop && l_settop;
}

// #1: StartTurboQuery(category) -> launches multi-threaded UDP sweep for ANY category!
static int Lua_StartTurboQuery(void* L) {
    if (!g_cfg.enable_server_browser_turbo) return 0;
    const char* cat = l_tolstring(L, 1, nullptr);
    uint16_t catBit = CategoryFromName(cat);
    LaunchPingJob(catBit, false);
    return 0;
}

static std::mutex                     g_failedBatchMtx;
static std::vector<CachedServerEntry> g_failedBatch;
static uint64_t                       g_failedLastFlushTick = 0;

static void FlushFailedBatchToHelper(bool force) {
    if (!g_useHelperProbe.load(std::memory_order_acquire) || !g_helperAlive.load(std::memory_order_acquire)) return;
    std::vector<CachedServerEntry> toSend;
    {
        std::lock_guard<std::mutex> lk(g_failedBatchMtx);
        if (g_failedBatch.empty()) return;
        uint64_t now = GetTickCount64();
        if (force || g_failedBatch.size() >= 24 || (now - g_failedLastFlushTick) >= 40ULL) {
            toSend.swap(g_failedBatch);
            g_failedLastFlushTick = now;
        }
    }
    if (!toSend.empty()) {
        uint32_t gen = g_queryGen.load(std::memory_order_acquire);
        SendHelperCmd(PROBE_CMD_ADD_TARGETS, gen, toSend.data(),
                      static_cast<uint32_t>(toSend.size() * sizeof(CachedServerEntry)));
    }
}

// #2: StopTurboQuery()
static int Lua_StopTurboQuery(void*) {
    uint32_t nextGen = g_queryGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> blk(g_failedBatchMtx);
        g_failedBatch.clear();
    }
    if (g_helperAlive.load(std::memory_order_acquire)) {
        SendHelperCmd(PROBE_CMD_STOP, nextGen, nullptr, 0);
    }
    std::lock_guard<std::mutex> lk(g_srvMtx);
    g_readyQueue.clear();
    SaveServerCacheLocked();
    return 0;
}

// #3: RecordServer(address, players, category, isFav)
static int Lua_RecordServer(void* L) {
    const char* addr = l_tolstring(L, 1, nullptr);
    int players      = static_cast<int>(l_tointeger(L, 2));
    const char* cat  = l_tolstring(L, 3, nullptr);
    bool isFav       = (l_toboolean(L, 4) != 0);

    uint32_t ipNet = 0; uint16_t portHost = 0;
    if (ParseIpPort(addr, ipNet, portHost)) {
        uint16_t catMask = CategoryFromName(cat);
        if (isFav) catMask |= CAT_FAVORITE;

        std::lock_guard<std::mutex> lk(g_srvMtx);
        LoadServerCacheLocked();
        uint64_t gKey = MakeAddrKey(ipNet, portHost);
        uint64_t qKey = gKey;
        auto git = g_gameToQueryKey.find(gKey);
        if (git != g_gameToQueryKey.end()) qKey = git->second;

        uint16_t pl = static_cast<uint16_t>(std::clamp(players, 0, 65535));
        auto it = g_knownServers.find(qKey);
        if (it == g_knownServers.end()) {
            g_knownServers[qKey]   = KnownServerInfo{pl, catMask, portHost};
            g_gameToQueryKey[gKey] = qKey;
            g_cacheDirty = true;
        } else {
            uint16_t newMask = static_cast<uint16_t>(it->second.catMask | catMask);
            if (it->second.lastPlayers != pl || it->second.catMask != newMask) {
                it->second.lastPlayers = pl;
                it->second.catMask     = newMask;
                g_cacheDirty = true;
            }
        }
        uint64_t now = GetTickCount64();
        if (g_cacheDirty && (now - g_lastSaveTick >= 4000)) {
            SaveServerCacheLocked();
        }
    }
    return 0;
}

// #4: DrainTurboServers(maxCount) -> array of ready server tables
static int Lua_DrainTurboServers(void* L) {
    FlushFailedBatchToHelper(false);
    int maxCount = static_cast<int>(l_tointeger(L, 1));
    if (maxCount <= 0 || maxCount > 512) maxCount = 300;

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
        if (s.catMask & CAT_LAN) TurboLog("LAN: menu drain %s %s %s", s.address.c_str(), s.gm.c_str(), s.map.c_str());
        l_createtable(L, 16, 0);
        l_pushinteger(L, s.ping);               l_rawseti(L, -2, 1);
        l_pushstring (L, s.name.c_str());       l_rawseti(L, -2, 2);
        l_pushstring (L, s.desc.c_str());       l_rawseti(L, -2, 3);
        l_pushstring (L, s.map.c_str());        l_rawseti(L, -2, 4);
        l_pushinteger(L, s.players);            l_rawseti(L, -2, 5);
        l_pushinteger(L, s.maxplayers);         l_rawseti(L, -2, 6);
        l_pushinteger(L, s.botplayers);         l_rawseti(L, -2, 7);
        l_pushboolean(L, s.pass ? 1 : 0);       l_rawseti(L, -2, 8);
        l_pushinteger(L, s.lastplayed);         l_rawseti(L, -2, 9);
        l_pushstring (L, s.address.c_str());    l_rawseti(L, -2, 10);
        l_pushstring (L, s.gm.c_str());         l_rawseti(L, -2, 11);
        l_pushstring (L, s.workshopid.c_str()); l_rawseti(L, -2, 12);
        l_pushboolean(L, s.isAnon ? 1 : 0);     l_rawseti(L, -2, 13);
        l_pushstring (L, s.netVersion.c_str()); l_rawseti(L, -2, 14);
        l_pushstring (L, s.loc.c_str());        l_rawseti(L, -2, 15);
        l_pushstring (L, s.gmcat.c_str());      l_rawseti(L, -2, 16);
        l_rawseti(L, -2, i + 1);
    }
    return 1;
}

// #5: IsTurboEnabled()
static int Lua_IsTurboEnabled(void* L) {
    l_pushboolean(L, g_cfg.enable_server_browser_turbo ? 1 : 0);
    return 1;
}

// #6: OnConnectStart()
static int Lua_OnConnectStart(void* L) {
    const char* address=l_gettop(L)>0 ? l_tolstring(L,1,nullptr) : nullptr;
    FastJoin_OnConnectStart(address);
    return 0;
}

// #7: IsFastJoinEnabled()
static int Lua_IsFastJoinEnabled(void* L) {
    l_pushboolean(L, g_cfg.enable_fast_join ? 1 : 0);
    return 1;
}

// #8: StartAddressProbe(inputStr) -> parallel 12-port / hostname UDP probe
static int Lua_StartAddressProbe(void* L) {
    const char* inp = l_tolstring(L, 1, nullptr);
    if (!inp || !inp[0]) return 0;

    uint32_t pgen = g_probeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (g_probeThread.joinable()) {
        g_probeThread.join();
    }
    {
        std::lock_guard<std::mutex> lk(g_probeMtx);
        g_probeResults.clear();
        g_probeHasUpdate = false;
        g_probeFinished  = false;
    }
    g_probeThread = std::thread(RunAddressProbeWorker, std::string(inp), pgen);
    return 0;
}

// #9: PollAddressProbe() -> returns (resultsTableOrNil, isFinished)
static int Lua_PollAddressProbe(void* L) {
    std::vector<ParsedServer> snap;
    bool finished = false;
    bool hasUpd   = false;
    {
        std::lock_guard<std::mutex> lk(g_probeMtx);
        hasUpd   = g_probeHasUpdate;
        finished = g_probeFinished;
        if (hasUpd) {
            snap = g_probeResults;
            g_probeHasUpdate = false;
        }
    }
    if (!hasUpd) {
        l_pushboolean(L, 0);
        l_pushboolean(L, finished ? 1 : 0);
        return 2;
    }
    l_createtable(L, static_cast<int>(snap.size()), 0);
    for (int i = 0; i < static_cast<int>(snap.size()); ++i) {
        const ParsedServer& s = snap[i];
        l_createtable(L, 8, 0);
        l_pushstring (L, s.address.c_str()); l_rawseti(L, -2, 1);
        l_pushstring (L, s.name.c_str());    l_rawseti(L, -2, 2);
        l_pushinteger(L, s.ping);            l_rawseti(L, -2, 3);
        l_pushstring (L, s.map.c_str());     l_rawseti(L, -2, 4);
        l_pushstring (L, s.gm.c_str());      l_rawseti(L, -2, 5);
        l_pushinteger(L, s.players);         l_rawseti(L, -2, 6);
        l_pushinteger(L, s.botplayers);      l_rawseti(L, -2, 7);
        l_pushinteger(L, s.maxplayers);      l_rawseti(L, -2, 8);
        l_rawseti(L, -2, i + 1);
    }
    l_pushboolean(L, finished ? 1 : 0);
    return 2;
}

// #10: NeedsPhase2Discovery() -> true if cold cache used empty=1 and still needs full pass
static int Lua_NeedsPhase2Discovery(void* L) {
    std::lock_guard<std::mutex> lk(g_srvMtx);
    bool need = g_cfg.enable_server_browser_turbo && g_cfg.server_browser_populated_first && (g_knownServers.size() < 500);
    l_pushboolean(L, need ? 1 : 0);
    return 1;
}

// #11: GetCacheCount(category) -> number of cached servers for that category
static int Lua_GetCacheCount(void* L) {
    const char* cat = l_tolstring(L, 1, nullptr);
    uint16_t catBit = CategoryFromName(cat);
    std::lock_guard<std::mutex> lk(g_srvMtx);
    LoadServerCacheLocked();
    size_t cnt = 0;
    for (const auto& kv : g_knownServers) {
        if ((kv.second.catMask & catBit) != 0) ++cnt;
    }
    l_pushinteger(L, static_cast<ptrdiff_t>(cnt));
    return 1;
}

// #12: EnqueueFailedAddress(address, category) -> routes Steamworks CallbackFailed
//      addresses through VPN-routed helper when gmod.exe is excluded from VPN.
static int Lua_EnqueueFailedAddress(void* L) {
    if (!g_useHelperProbe.load(std::memory_order_acquire)) {
        l_pushboolean(L, 0);
        return 1;
    }
    const char* addr = l_tolstring(L, 1, nullptr);
    const char* cat  = l_tolstring(L, 2, nullptr);
    uint32_t ipNet = 0; uint16_t portHost = 0;
    if (!ParseIpPort(addr, ipNet, portHost)) {
        l_pushboolean(L, 1);
        return 1;
    }

    uint16_t catMask = CategoryFromName(cat);
    uint16_t qPort   = portHost;
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        auto git = g_gameToQueryKey.find(MakeAddrKey(ipNet, portHost));
        if (git != g_gameToQueryKey.end()) {
            qPort = static_cast<uint16_t>(git->second & 0xFFFFu);
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_failedBatchMtx);
        g_failedBatch.push_back(CachedServerEntry{ipNet, qPort, 1, catMask, portHost});
        if (qPort != portHost) {
            g_failedBatch.push_back(CachedServerEntry{ipNet, portHost, 1, catMask, portHost});
        }
    }
    FlushFailedBatchToHelper(false);
    l_pushboolean(L, 1);
    return 1;
}

static int Lua_LanTrace(void* L) {
    const char* msg = l_tolstring(L, 1, nullptr);
    if (msg) TurboLog("LAN: %.160s", msg);
    return 0;
}

static const char* kMenuLuaBootstrap = R"LUA(
local fnStart, fnStop, fnRecord, fnDrain, fnEnabled, fnOnConnect, fnFastJoin, fnProbeStart, fnProbePoll, fnNeedPhase2, fnCacheCount, fnEnqueueFailed, lanTrace, lanTest = ...
if not GetServers or not pnlMainMenu or not serverlist then return end

-- ============================================================================
-- FastJoin v3.4: Eliminate loading.lua O(N^2) RefreshDownloadables() disk storm
-- ============================================================================
local function PatchLoadingPanel(lp)
    if not IsValid(lp) or lp._gtFastJoinPatched then return end
    lp._gtFastJoinPatched = true

    local origActivate = lp.OnActivate
    local existsCache = {}
    local lastDlCheck = 0
    local lastStatusIpc = 0
    local lastRawStatus
    function lp:OnActivate()
        existsCache, lastDlCheck, lastStatusIpc, lastRawStatus = {}, 0, 0, nil
        self.OldStatus = nil
        if fnFastJoin() then fnOnConnect() end
        if origActivate then return origActivate(self) end
    end

    -- Keep the original formatting, translation and notifications. Skip
    -- unchanged strings before the panel repeatedly applies Lua patterns.
    local origCheck = lp.CheckForStatusChanges
    if origCheck and GetLoadStatus then
        function lp:CheckForStatusChanges()
            if fnFastJoin() then
                local raw = GetLoadStatus()
                if raw == lastRawStatus then return end
                lastRawStatus = raw
            end
            return origCheck(self)
        end
    end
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
            fnOnConnect(addr)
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

-- ============================================================================
-- Chromium JS Batcher v6.2: Memoized StripWeirdSymbols + DoWeHaveMap + O(1) UpdateGamemodeInfo
-- ============================================================================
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
                    if (stripCount < 8192) { stripCache[name] = r; stripCount++; }
                    return r;
                };
            }

            if (typeof DoWeHaveMap === 'function' && !window._gtOrigHasMap) {
                var origHasMap = DoWeHaveMap;
                var mapCache = Object.create(null);
                var mapCount = 0;
                window._gtOrigHasMap = origHasMap;
                window.DoWeHaveMap = function(map) {
                    if (!map) return false;
                    var c = mapCache[map];
                    if (c !== undefined) return c;
                    var r = origHasMap(map);
                    if (mapCount < 4096) { mapCache[map] = r; mapCount++; }
                    return r;
                };
            }

            if (typeof UpdateGamemodeInfo === 'function' && !window._gtOrigUpdGm) {
                window._gtOrigUpdGm = UpdateGamemodeInfo;
                window.UpdateGamemodeInfo = function(server, type) {
                    var gi = GetGamemodeInfo(server.gamemode);
                    if (!gi.titles) { gi.titles = {}; gi._btScore = -1; gi._btKey = ""; }
                    if (server.desc == server.gamemode.toLowerCase() && gi._capTitle) {
                        server.desc = gi._capTitle;
                    }
                    if (!gi._capTitle && server.desc != server.desc.toLowerCase() && server.desc.toLowerCase() == server.gamemode.toLowerCase()) {
                        gi._capTitle = server.desc;
                    }
                    var addScore = (server.desc == server.gamemode) ? 0 : Math.min(server.players, 10);
                    var curT = (gi.titles[server.desc] || 0) + addScore;
                    gi.titles[server.desc] = curT;
                    if (gi._btScore < 0 || curT > gi._btScore || (gi._btScore === 0 && addScore === 0 && !gi._btKey)) {
                        gi._btScore = curT;
                        gi._btKey = server.desc;
                    }
                    gi.title = gi._btKey;

                    if (server.category != "") {
                        if (!gi.categories) { gi.categories = {}; gi._bcScore = 0; gi._bcKey = ""; }
                        var curC = (gi.categories[server.category] || 0) + 1;
                        gi.categories[server.category] = curC;
                        if (curC > gi._bcScore) {
                            gi._bcScore = curC;
                            gi._bcKey = server.category;
                        }
                        gi.tag = gi._bcKey;
                        if (gi.tag) gi.tag_set = true;
                    }
                    if (!gi.tag_set) {
                        var tl = gi.title.toLowerCase();
                        if (tl.indexOf("roleplay") != -1 || gi.title.indexOf(" RP") != -1 || gi.title.indexOf("RP ") != -1 || gi.title.indexOf("RP") == gi.title.length - 2) {
                            gi.tag = "rp";
                        } else {
                            gi.tag = "";
                        }
                    }
                    if (server.workshopid != "" && server.workshopid != "0") {
                        if (!gi.wsid) { gi.wsid = {}; gi._bwScore = 0; gi._bwKey = ""; }
                        var curW = (gi.wsid[server.workshopid] || 0) + 1;
                        gi.wsid[server.workshopid] = curW;
                        if (curW > gi._bwScore) {
                            gi._bwScore = curW;
                            gi._bwKey = server.workshopid;
                        }
                        gi.workshopid = gi._bwKey;
                    }
                    var gm = GetGamemode(server.gamemode, type);
                    if (gm && server.flag != "") {
                        if (!gm.flags) gm.flags = {};
                        gm.flags[server.flag] = true;
                        gm.hasflags = true;
                    }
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
                    origDigest(RootScope, 35);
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
local probeActive = false

local function FlushBatch(force)
    if batchCount == 0 then return end
    local now = SysTime()
    if not force and batchCount < 150 and (now - lastFlush) < 0.025 then return end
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

local fallbackNetVer = (type(NETVERSIONSTR) == "string" and string.gsub(NETVERSIONSTR, "%D", "")) or ""
if fallbackNetVer == "" then fallbackNetVer = tostring(VERSION or "") end

local function EnqueueServer(cat, id, ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, loc, gmcat)
    if not address or seenMap[address] then return end
    seenMap[address] = true

    local bl = blCache[address]
    if bl == nil then
        bl = (IsServerBlacklisted(address, name, desc, gm, map) ~= nil)
        blCache[address] = bl
    end
    if bl then
        if cat == "lan" then lanTrace("filtered by menu blacklist") end
        return
    end
    if cat == "lan" then lanTrace("enqueue " .. address) end

    local isFav = serverlist.IsServerFavorite(address) and "true" or "false"
    local passStr = (pass == true or pass == "1" or pass == "true") and "1" or "0"
    local netVerStr = tostring(netVersion or "")
    if netVerStr == "" or netVerStr == "0" then netVerStr = fallbackNetVer end
    batchCount = batchCount + 1
    pendingBatch[batchCount] = {
        cat, id, ping or 0, name or "", desc or "", map or "",
        players or 0, maxplayers or 0, botplayers or 0,
        passStr, lastplayed or 0, address or "", gm or "",
        tostring(workshopid or "0"), isAnon and true or false,
        netVerStr, isFav, loc or "", gmcat or ""
    }
    if batchCount >= 150 then
        FlushBatch(true)
    end
end

if lanTest then
    _G.GModTurboLanTrace = lanTrace
    timer.Simple(3, function()
        if not IsValid(pnlMainMenu) then return end
        pnlMainMenu:Call([[
            (function(){
                location.hash = "#/servers/";
                var tries=0, t=setInterval(function(){
                    if (++tries>40) {clearInterval(t);return;}
                    if (!window.Scope || !Scope.SwitchType) return;
                    clearInterval(t);
                    Scope.SwitchType("lan");
                    UpdateDigest(RootScope, 10);
                    [2000,5000,9000].forEach(function(delay){
                        setTimeout(function(){
                            var rows=Array.from(document.querySelectorAll('.gamemode .name')).filter(function(e){return e.getClientRects().length>0;});
                            var dark=rows.some(function(e){return /darkrp/i.test(e.textContent);});
                            lua.Run("GModTurboLanTrace( %s )", "tab="+RootScope.ServerType+" count="+RootScope.ServerCount.lan+" visible="+rows.length+" DarkRP="+dark);
                        },delay);
                    });
                },150);
            })();
        ]])
    end)
end

local origGetServers    = GetServers
local origDoStopServers = DoStopServers
local origFindAtAddr    = FindServersAtAddress
local querySeq          = 0

function DoStopServers(category)
    querySeq = querySeq + 1
    stopFlags[category] = true
    fnStop()
    FlushBatch(true)
    activeCat = nil
    activeId  = nil
    return origDoStopServers(category)
end

local function RunSteamQueryPhase(catSafe, idSafe, isPhase2)
    local data = {
        Callback = function(ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, luaVersion, loc, gmcat)
            if stopFlags[catSafe] then return false end
            local fav = serverlist.IsServerFavorite(address) and true or false
            fnRecord(address, players or 0, catSafe, fav)
            EnqueueServer(catSafe, idSafe, ping, name, desc, map, players, maxplayers, botplayers, pass, lastplayed, address, gm, workshopid, isAnon, netVersion, loc, gmcat)
            return not stopFlags[catSafe]
        end,
        CallbackFailed = function(address)
            if stopFlags[catSafe] or seenMap[address] then return not stopFlags[catSafe] end
            -- A placeholder would mask the later LAN helper reply in seenMap.
            if catSafe == "lan" then return true end
            if fnEnqueueFailed and fnEnqueueFailed(address, catSafe) then
                return not stopFlags[catSafe]
            end
            if catSafe == "internet" then
                return not stopFlags[catSafe]
            end
            local ver = fallbackNetVer
            EnqueueServer(catSafe, idSafe, 2000, language.FormatPhrase("server_noresponse", address),
                          language.GetPhrase("server_gamemode_unreachable"), "no_map", 0, 2, 0, false, 0,
                          address, "unkn", "0", true, ver, "", "")
            return not stopFlags[catSafe]
        end,
        Finished = function()
            FlushBatch(true)
            if not isPhase2 and catSafe == "internet" and not stopFlags[catSafe] and fnNeedPhase2() then
                RunSteamQueryPhase(catSafe, idSafe, true)
                return
            end
            if IsValid(pnlMainMenu) then
                pnlMainMenu:Call("FinishedServers( '" .. catSafe .. "' )")
            end
        end,
        Type = catSafe,
        GameDir = isPhase2 and "__gt_all" or "garrysmod",
        AppID = 4000,
    }
    serverlist.Query(data)
end

function GetServers(category, id)
    if not fnEnabled() then
        return origGetServers(category, id)
    end

    jsInjected = false
    EnsureJSBatcher()

    querySeq = querySeq + 1
    local mySeq   = querySeq
    local catSafe = string.JavascriptSafe(category)
    local idSafe  = string.JavascriptSafe(id)
    stopFlags[catSafe] = false
    seenMap      = {}
    pendingBatch = {}
    batchCount   = 0
    activeCat    = catSafe
    activeId     = idSafe

    -- 1. Launch Multi-Threaded UDP A2S_INFO Worker Pool across ANY category (internet/favorite/history/lan/friends)!
    fnStart(catSafe)

    -- 2. Defer Steamworks discovery briefly (~0.75s) when cache is warm so Steam.exe does NOT compete with our UDP sweep!
    if catSafe == "internet" and fnCacheCount(catSafe) >= 200 and timer and type(timer.Simple) == "function" then
        timer.Simple(0.75, function()
            if mySeq == querySeq and not stopFlags[catSafe] then
                RunSteamQueryPhase(catSafe, idSafe, false)
            end
        end)
    else
        RunSteamQueryPhase(catSafe, idSafe, false)
    end
end

function FindServersAtAddress(inputStr)
    if not fnEnabled() or not origFindAtAddr then
        if origFindAtAddr then return origFindAtAddr(inputStr) end
        return
    end
    probeActive = true
    fnProbeStart(tostring(inputStr or ""))
end

hook.Add("Think", "GModTurbo_ServerBrowserDrain", function()
    if activeCat and not stopFlags[activeCat] then
        local ready = fnDrain(300)
        if ready and #ready > 0 then
            for i = 1, #ready do
                local s = ready[i]
                EnqueueServer(activeCat, activeId, s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8],
                              s[9], s[10], s[11], s[12], s[13], s[14], s[15], s[16])
            end
        end
        FlushBatch(false)
    end

    if probeActive then
        local res, done = fnProbePoll()
        if type(res) == "table" and IsValid(pnlMainMenu) then
            local out = {}
            for i = 1, #res do
                local s = res[i]
                out[i] = {
                    address    = string.JavascriptSafe(s[1] or ""),
                    name       = string.JavascriptSafe(s[2] or ""),
                    ping       = s[3] or 0,
                    map        = string.JavascriptSafe(s[4] or ""),
                    gamemode   = string.JavascriptSafe(s[5] or ""),
                    favorite   = serverlist.IsServerFavorite(s[1] or ""),
                    players    = s[6] or 0,
                    botplayers = s[7] or 0,
                    maxplayers = s[8] or 0,
                }
            end
            local json = util.TableToJSON(out) or "[]"
            pnlMainMenu:Call("ReceiveFoundServers(" .. json .. ")")
        end
        if done then
            probeActive = false
        end
    end
end)
)LUA";

static const char* kMenuBootTurboLua = R"LUA(
if _G._gtMenuBootPatched then return end
_G._gtMenuBootPatched = true
local bootT0 = SysTime()

local function deferOnce(globalName, windowSec, delaySec)
    local orig = _G[globalName]
    if type(orig) ~= "function" then return end
    local done = false
    _G[globalName] = function(...)
        if not done and (SysTime() - bootT0) < windowSec then
            done = true
            local args = { ... }
            local argc = select("#", ...)
            timer.Simple(delaySec, function()
                orig(unpack(args, 1, argc))
            end)
            return
        end
        return orig(...)
    end
end

deferOnce("ChangeBackground",       0.4, 0.35)
deferOnce("UpdateLanguages",        0.6, 0.50)
deferOnce("UpdateGames",            0.8, 0.80)
deferOnce("UpdateServerSettings",   0.8, 0.85)
deferOnce("LoadLastMap",            0.9, 0.95)
deferOnce("UpdateSubscribedAddons", 1.2, 1.40)

if timer and type(timer.Create) == "function" then
    local origTimerCreate = timer.Create
    local mapsDeferred = false
    function timer.Create(id, delay, reps, fn)
        if not mapsDeferred and id == "menu_refreshmaps" and delay and delay <= 0.2 and (SysTime() - bootT0) < 1.8 then
            mapsDeferred = true
            return origTimerCreate(id, 2.2, reps, fn)
        end
        return origTimerCreate(id, delay, reps, fn)
    end
end
)LUA";

static std::atomic<bool> g_menuBootPatched{false};
static std::atomic<bool> g_menuInjected{false};
static std::atomic<bool> g_prewarmStarted{false};
static std::atomic<uint64_t> g_menuInjectedTick{0};
static uint64_t          g_lastCheckTick = 0;

} // namespace

void MenuBootTurbo_OnPreCycle(void* pMenuLuaState) {
    if (!pMenuLuaState || !g_cfg.enable_fast_boot ||
        g_menuBootPatched.load(std::memory_order_acquire)) {
        return;
    }
    if (!ResolveMenuLuaApi()) return;

    int top = l_gettop(pMenuLuaState);
    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "ChangeBackground");
    bool hasBg = (l_type(pMenuLuaState, -1) == kLuaTFunction);
    l_settop(pMenuLuaState, top);
    if (!hasBg) return;

    if (l_loadstring(pMenuLuaState, kMenuBootTurboLua) == 0) {
        if (l_pcall(pMenuLuaState, 0, 0, 0) == 0) {
            g_menuBootPatched.store(true, std::memory_order_release);
            TurboLog("FastBoot v3: MenuBoot Turbo v2 active (deferred BG 0.35s, Lang 0.5s, Games/Settings/LastMap 0.8s, Addons 1.4s, Maps 2.2s).");
        } else {
            const char* err = l_tolstring(pMenuLuaState, -1, nullptr);
            TurboLog("FastBoot v2: MenuBoot Turbo Lua error: %s", err ? err : "unknown");
        }
    }
    l_settop(pMenuLuaState, top);
}

void ServerBrowserTurbo_TryHook() {
    if (!g_cfg.enable_server_browser_turbo) return;

    // Delay multi-category UDP pre-warm until 1.2s AFTER Main Menu is live (skip if user already opened server browser!)
    if (g_cfg.server_browser_prewarm && g_menuInjected.load(std::memory_order_acquire) &&
        g_menuInjectedTick > 0 && (GetTickCount64() - g_menuInjectedTick) >= 1200ULL &&
        !g_prewarmStarted.exchange(true)) {
        if (g_queryGen.load(std::memory_order_acquire) == 0) {
            LaunchPingJob(CAT_INTERNET | CAT_FAVORITE | CAT_HISTORY, true);
        }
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

    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "GetServers");
    bool hasGetServers = (l_type(pMenuLuaState, -1) == kLuaTFunction);
    l_getfield(pMenuLuaState, kLuaGlobalsIndex, "pnlMainMenu");
    int tPnl = l_type(pMenuLuaState, -1);
    bool hasPnl = (tPnl == kLuaTTable || tPnl == kLuaTUserdata);
    l_settop(pMenuLuaState, top);

    if (!hasGetServers || !hasPnl) return;


    if (l_loadstring(pMenuLuaState, kMenuLuaBootstrap) == 0) {
        l_pushcclosure(pMenuLuaState, &Lua_StartTurboQuery,      0);
        l_pushcclosure(pMenuLuaState, &Lua_StopTurboQuery,       0);
        l_pushcclosure(pMenuLuaState, &Lua_RecordServer,         0);
        l_pushcclosure(pMenuLuaState, &Lua_DrainTurboServers,    0);
        l_pushcclosure(pMenuLuaState, &Lua_IsTurboEnabled,       0);
        l_pushcclosure(pMenuLuaState, &Lua_OnConnectStart,       0);
        l_pushcclosure(pMenuLuaState, &Lua_IsFastJoinEnabled,    0);
        l_pushcclosure(pMenuLuaState, &Lua_StartAddressProbe,    0);
        l_pushcclosure(pMenuLuaState, &Lua_PollAddressProbe,     0);
        l_pushcclosure(pMenuLuaState, &Lua_NeedsPhase2Discovery, 0);
        l_pushcclosure(pMenuLuaState, &Lua_GetCacheCount,        0);
        l_pushcclosure(pMenuLuaState, &Lua_EnqueueFailedAddress, 0);
        l_pushcclosure(pMenuLuaState, &Lua_LanTrace, 0);
        l_pushboolean(pMenuLuaState, wcsstr(GetCommandLineW(), L"-turbolantest") != nullptr);
        if (l_pcall(pMenuLuaState, 14, 0, 0) == 0) {
            g_menuInjectedTick = GetTickCount64();
            g_menuInjected.store(true, std::memory_order_release);
            TurboLog("ServerBrowserTurbo 7: Paced 6-8T UDP A2S pool + SIO_UDP_CONNRESET fix + anti-contention Steam deferral + O(1) JS batcher ready.");
        } else {
            const char* err = l_tolstring(pMenuLuaState, -1, nullptr);
            TurboLog("ServerBrowserTurbo: Menu Lua bootstrap error: %s", err ? err : "unknown");
        }
    }
    l_settop(pMenuLuaState, top);
}

void ServerBrowserTurbo_OnMenuClose() {
    g_menuBootPatched.store(false, std::memory_order_release);
    g_menuInjected.store(false, std::memory_order_release);
    g_menuInjectedTick = 0;
    g_lastCheckTick = 0;
}

void ServerBrowserTurbo_Shutdown() {
    std::lock_guard<std::mutex> coordinator(g_coordMutex);
    g_pingStop.store(true, std::memory_order_release);
    g_queryGen.fetch_add(1, std::memory_order_acq_rel);
    g_probeGen.fetch_add(1, std::memory_order_acq_rel);
    if (g_coordThread.joinable()) {
        g_coordThread.join();
    }
    if (g_probeThread.joinable()) {
        g_probeThread.join();
    }
    ShutdownHelper();
    {
        std::lock_guard<std::mutex> lk(g_srvMtx);
        if (g_cacheLoaded) SaveServerCacheLocked();
    }
}
