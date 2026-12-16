#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "server_browser_common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sbt;

namespace {

static HANDLE           g_hIn  = INVALID_HANDLE_VALUE;
static HANDLE           g_hOut = INVALID_HANDLE_VALUE;
static std::mutex       g_outMtx;
static std::atomic<uint32_t> g_activeGen{0};
static std::atomic<bool>     g_shutdown{false};

static bool SendEvent(uint16_t type, uint32_t gen, const void* payload, uint32_t payloadBytes) {
    ProbeMsgHdr hdr{};
    hdr.magic        = kProbePipeMagic;
    hdr.type         = type;
    hdr.reserved     = 0;
    hdr.gen          = gen;
    hdr.payloadBytes = payloadBytes;

    std::lock_guard<std::mutex> lk(g_outMtx);
    if (!WriteExactHandle(g_hOut, &hdr, sizeof(hdr))) return false;
    if (payloadBytes > 0 && payload) {
        if (!WriteExactHandle(g_hOut, payload, payloadBytes)) return false;
    }
    return true;
}

static uint32_t RunSampleProbe(const std::vector<CachedServerEntry>& targets, uint32_t gen) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return 0;
    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    DisableUdpConnReset(sock);

    LARGE_INTEGER freq{}, t0{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    double invFreqMs = 1000.0 / double(freq.QuadPart);

    std::unordered_set<uint64_t> seen;
    size_t sentIdx = 0;
    uint32_t hits = 0;
    uint8_t rxBuf[2048];

    while (!g_shutdown.load(std::memory_order_relaxed) &&
           g_activeGen.load(std::memory_order_relaxed) == gen) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double elapsed = double(now.QuadPart - t0.QuadPart) * invFreqMs;

        while (sentIdx < targets.size() && elapsed >= double(sentIdx) * 3.5) {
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

        if (sentIdx >= targets.size() && (elapsed >= 450.0 || hits >= targets.size())) break;
        WSAPOLLFD pfd{sock, POLLRDNORM, 0};
        WSAPoll(&pfd, 1, 2);
    }

    closesocket(sock);
    return hits;
}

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

struct HelperSweepCtx {
    std::mutex                     workMtx;
    std::vector<CachedServerEntry> targets;
    size_t                         nextIdx = 0;
    std::unordered_set<uint64_t>   queuedKeys;

    std::atomic<uint32_t>          responded{0};
    std::atomic<uint32_t>          sentCount{0};
    std::atomic<int64_t>           nextPaceTick{0};
    int64_t                        ticksPerPkt = 0;
    uint32_t                       gen         = 0;
    uint16_t                       queryCat    = CAT_INTERNET;
    bool                           lanBcast    = false;
    double                         invFreqMs   = 0.0;
    std::atomic<bool>              running{false};
};

static std::mutex                      g_sweepMtx;
static std::shared_ptr<HelperSweepCtx> g_curSweep;
static std::thread                     g_sweepThread;

static void HelperWorkerProc(std::shared_ptr<HelperSweepCtx> ctx, uint32_t workerId) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return;

    u_long nonBlock = 1;
    ioctlsocket(sock, FIONBIO, &nonBlock);
    DisableUdpConnReset(sock);

    int bufSz = 4 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSz), sizeof(bufSz));
    if (ctx->lanBcast && workerId == 0) {
        BOOL bcast = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    }

    static constexpr size_t kMaxInFlightPerWorker = 160;
    static constexpr size_t kChunkSize            = 8;
    static constexpr double kRetryAfterMs         = 280.0;
    static constexpr double kTimeoutMs            = 1200.0;

    std::unordered_map<uint64_t, InFlightQuery> inFlight;
    inFlight.reserve(kMaxInFlightPerWorker * 2);
    std::unordered_set<uint64_t> doneSet;
    doneSet.reserve(512);

    std::vector<CachedServerEntry> staged;
    staged.reserve(kChunkSize);
    size_t stagedPos = 0;

    auto tryClaimPaceSlot = [&](int64_t nowTick) -> bool {
        if (ctx->ticksPerPkt <= 0) return true;
        int64_t cur = ctx->nextPaceTick.load(std::memory_order_relaxed);
        if (nowTick < cur) return false;
        int64_t next = nowTick + ctx->ticksPerPkt;
        return ctx->nextPaceTick.compare_exchange_strong(cur, next, std::memory_order_relaxed);
    };

    uint8_t rxBuf[2048];
    std::vector<uint8_t> serBuf;
    serBuf.reserve(512);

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

    LARGE_INTEGER lanTailStart{};
    QueryPerformanceCounter(&lanTailStart);

    while (!g_shutdown.load(std::memory_order_relaxed) &&
           g_activeGen.load(std::memory_order_relaxed) == ctx->gen) {

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        bool noMoreGlobalWork = false;
        if (stagedPos >= staged.size() && inFlight.size() < kMaxInFlightPerWorker) {
            staged.clear();
            stagedPos = 0;
            std::lock_guard<std::mutex> lk(ctx->workMtx);
            if (ctx->nextIdx >= ctx->targets.size()) {
                noMoreGlobalWork = true;
            } else {
                size_t end = std::min(ctx->targets.size(), ctx->nextIdx + kChunkSize);
                staged.assign(ctx->targets.begin() + ctx->nextIdx, ctx->targets.begin() + end);
                ctx->nextIdx = end;
            }
        }

        while (stagedPos < staged.size() && inFlight.size() < kMaxInFlightPerWorker) {
            QueryPerformanceCounter(&now);
            if (!tryClaimPaceSlot(now.QuadPart)) break;

            const auto& e = staged[stagedPos++];
            uint64_t key = MakeAddrKey(e.ipNet, e.portHost);
            if (doneSet.count(key) || inFlight.count(key)) continue;

            sockaddr_in sin{};
            sin.sin_family      = AF_INET;
            sin.sin_addr.s_addr = e.ipNet;
            sin.sin_port        = htons(e.portHost);

            int rc = sendto(sock, reinterpret_cast<const char*>(kA2SQuery), sizeof(kA2SQuery),
                            0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
            if (rc != SOCKET_ERROR) {
                ctx->sentCount.fetch_add(1, std::memory_order_relaxed);
                InFlightQuery q{};
                q.key       = key;
                q.ipNet     = e.ipNet;
                q.portHost  = e.portHost;
                q.catMask   = e.catMask ? e.catMask : ctx->queryCat;
                q.firstSend = now;
                q.lastSend  = now;
                inFlight.emplace(key, q);
            }
        }

        for (int spin = 0; spin < 128; ++spin) {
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
            if (n < 9) continue;
            if (rxBuf[0] != 0xFF || rxBuf[1] != 0xFF || rxBuf[2] != 0xFF || rxBuf[3] != 0xFF) continue;

            uint32_t fromIp   = from.sin_addr.s_addr;
            uint16_t fromPort = ntohs(from.sin_port);
            uint64_t key      = MakeAddrKey(fromIp, fromPort);
            uint8_t  pktType  = rxBuf[4];

            if (pktType == 0x41) {
                auto it = inFlight.find(key);
                if (it != inFlight.end()) {
                    std::memcpy(it->second.chall, rxBuf + 5, 4);
                    it->second.hasChall = 1;
                    QueryPerformanceCounter(&it->second.lastSend);
                }
                uint8_t qChall[29];
                std::memcpy(qChall, kA2SQuery, 25);
                std::memcpy(qChall + 25, rxBuf + 5, 4);
                sendto(sock, reinterpret_cast<const char*>(qChall), sizeof(qChall),
                       0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                continue;
            }

            if (pktType == 0x49) {
                if (!doneSet.insert(key).second) continue;

                LARGE_INTEGER tRx{};
                QueryPerformanceCounter(&tRx);

                int pingMs = 25;
                uint16_t catMask = ctx->queryCat;
                auto it = inFlight.find(key);
                if (it != inFlight.end()) {
                    pingMs  = static_cast<int>(std::round(double(tRx.QuadPart - it->second.firstSend.QuadPart) * ctx->invFreqMs));
                    catMask = it->second.catMask;
                    inFlight.erase(it);
                }

                ParsedServer srv{};
                if (ParseA2SInfoPacket(rxBuf, static_cast<size_t>(n), fromIp, fromPort, pingMs, srv)) {
                    srv.catMask = catMask;
                    ctx->responded.fetch_add(1, std::memory_order_relaxed);
                    serBuf.clear();
                    SerializeParsedServer(srv, serBuf);
                    SendEvent(PROBE_EVT_SERVER, ctx->gen, serBuf.data(), static_cast<uint32_t>(serBuf.size()));
                }
            }
        }

        QueryPerformanceCounter(&now);
        for (auto it = inFlight.begin(); it != inFlight.end(); ) {
            double totalWait = double(now.QuadPart - it->second.firstSend.QuadPart) * ctx->invFreqMs;
            double sinceLast = double(now.QuadPart - it->second.lastSend.QuadPart)  * ctx->invFreqMs;
            if (totalWait >= kTimeoutMs) {
                doneSet.insert(it->first);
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

        if (noMoreGlobalWork && stagedPos >= staged.size() && inFlight.empty()) {
            if (!(ctx->lanBcast && workerId == 0 &&
                  double(now.QuadPart - lanTailStart.QuadPart) * ctx->invFreqMs < 220.0)) {
                break;
            }
        }

        WSAPOLLFD pfd{sock, POLLRDNORM, 0};
        WSAPoll(&pfd, 1, (stagedPos < staged.size() && inFlight.size() < kMaxInFlightPerWorker) ? 0 : 1);
    }

    closesocket(sock);
}

static void StartSweep(std::vector<CachedServerEntry> targets, uint32_t gen,
                       uint32_t pps, uint32_t workersN, uint16_t queryCat, bool lanBcast) {
    g_activeGen.store(gen, std::memory_order_release);
    if (g_sweepThread.joinable()) g_sweepThread.join();

    LARGE_INTEGER freq{}, tStart{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);

    auto ctx = std::make_shared<HelperSweepCtx>();
    ctx->targets   = std::move(targets);
    ctx->gen       = gen;
    ctx->queryCat  = queryCat;
    ctx->lanBcast  = lanBcast;
    ctx->invFreqMs = 1000.0 / double(freq.QuadPart);
    ctx->ticksPerPkt = std::max<int64_t>(1, freq.QuadPart / std::max<uint32_t>(pps, 100));
    ctx->nextPaceTick.store(tStart.QuadPart, std::memory_order_relaxed);
    ctx->running.store(true, std::memory_order_release);

    for (const auto& t : ctx->targets) {
        ctx->queuedKeys.insert(MakeAddrKey(t.ipNet, t.portHost));
    }

    {
        std::lock_guard<std::mutex> lk(g_sweepMtx);
        g_curSweep = ctx;
    }

    uint32_t wc = std::clamp<uint32_t>(workersN, 1, 16);
    if (lanBcast && ctx->targets.size() <= 32) wc = 2;

    g_sweepThread = std::thread([ctx, wc, tStart]() {
        std::vector<std::thread> pool;
        pool.reserve(wc);
        for (uint32_t w = 0; w < wc; ++w) {
            pool.emplace_back(HelperWorkerProc, ctx, w);
        }
        for (auto& t : pool) {
            if (t.joinable()) t.join();
        }
        ctx->running.store(false, std::memory_order_release);

        LARGE_INTEGER tEnd{};
        QueryPerformanceCounter(&tEnd);
        ProbeSweepDone done{};
        done.got     = ctx->responded.load(std::memory_order_relaxed);
        done.sent    = ctx->sentCount.load(std::memory_order_relaxed);
        done.totalMs = static_cast<uint32_t>(double(tEnd.QuadPart - tStart.QuadPart) * ctx->invFreqMs);
        SendEvent(PROBE_EVT_SWEEP_DONE, ctx->gen, &done, sizeof(done));
    });
}

static void RunAddrProbe(uint32_t ipNet, uint16_t explicitPort, uint32_t gen) {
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
    if (sock == INVALID_SOCKET) {
        SendEvent(PROBE_EVT_ADDR_DONE, gen, nullptr, 0);
        return;
    }
    u_long nb = 1;
    ioctlsocket(sock, FIONBIO, &nb);
    DisableUdpConnReset(sock);

    LARGE_INTEGER freq{}, tStart{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);
    double invFreqMs = 1000.0 / double(freq.QuadPart);

    std::unordered_map<uint16_t, LARGE_INTEGER> sentAt;
    std::unordered_set<uint16_t> donePorts;

    auto sendAll = [&]() {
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
            if (!sentAt.count(p)) sentAt[p] = now;
        }
    };

    sendAll();
    bool retried = false;
    uint8_t rxBuf[2048];
    std::vector<uint8_t> serBuf;

    while (!g_shutdown.load(std::memory_order_relaxed)) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double elapsed = double(now.QuadPart - tStart.QuadPart) * invFreqMs;
        if (!retried && elapsed >= 200.0) {
            retried = true;
            sendAll();
        }
        if (elapsed >= 700.0 || donePorts.size() >= ports.size()) break;

        for (int spin = 0; spin < 32; ++spin) {
            sockaddr_in from{};
            int flen = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf),
                             0, reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 0) break;
            if (n < 9 || rxBuf[0] != 0xFF || rxBuf[1] != 0xFF || rxBuf[2] != 0xFF || rxBuf[3] != 0xFF) continue;
            uint16_t p = ntohs(from.sin_port);
            if (rxBuf[4] == 0x41) {
                uint8_t q[29];
                std::memcpy(q, kA2SQuery, 25);
                std::memcpy(q + 25, rxBuf + 5, 4);
                sendto(sock, reinterpret_cast<const char*>(q), sizeof(q),
                       0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
                continue;
            }
            if (rxBuf[4] == 0x49 && n >= 20) {
                if (!donePorts.insert(p).second) continue;
                LARGE_INTEGER tRx{};
                QueryPerformanceCounter(&tRx);
                int pingMs = 20;
                auto it = sentAt.find(p);
                if (it != sentAt.end()) {
                    pingMs = static_cast<int>(std::round(double(tRx.QuadPart - it->second.QuadPart) * invFreqMs));
                }
                ParsedServer srv{};
                if (ParseA2SInfoPacket(rxBuf, static_cast<size_t>(n), from.sin_addr.s_addr, p, pingMs, srv)) {
                    serBuf.clear();
                    SerializeParsedServer(srv, serBuf);
                    SendEvent(PROBE_EVT_ADDR_SERVER, gen, serBuf.data(), static_cast<uint32_t>(serBuf.size()));
                }
            }
        }

        WSAPOLLFD pfd{sock, POLLRDNORM, 0};
        WSAPoll(&pfd, 1, 5);
    }

    closesocket(sock);
    SendEvent(PROBE_EVT_ADDR_DONE, gen, nullptr, 0);
}

} // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    WSADATA wd{};
    WSAStartup(MAKEWORD(2, 2), &wd);

    g_hIn  = GetStdHandle(STD_INPUT_HANDLE);
    g_hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (g_hIn == INVALID_HANDLE_VALUE || g_hOut == INVALID_HANDLE_VALUE) {
        return 1;
    }

    std::thread addrThread;
    std::vector<uint8_t> payload;

    while (!g_shutdown.load(std::memory_order_relaxed)) {
        ProbeMsgHdr hdr{};
        if (!ReadExactHandle(g_hIn, &hdr, sizeof(hdr))) break;
        if (hdr.magic != kProbePipeMagic || hdr.payloadBytes > 16 * 1024 * 1024) break;

        payload.resize(hdr.payloadBytes);
        if (hdr.payloadBytes > 0) {
            if (!ReadExactHandle(g_hIn, payload.data(), hdr.payloadBytes)) break;
        }

        switch (hdr.type) {
            case PROBE_CMD_SAMPLE: {
                size_t cnt = payload.size() / sizeof(CachedServerEntry);
                std::vector<CachedServerEntry> targets(cnt);
                if (cnt > 0) std::memcpy(targets.data(), payload.data(), cnt * sizeof(CachedServerEntry));
                g_activeGen.store(hdr.gen, std::memory_order_release);
                uint32_t hits = RunSampleProbe(targets, hdr.gen);
                ProbeSampleRes res{hits, static_cast<uint32_t>(cnt)};
                SendEvent(PROBE_EVT_SAMPLE_RES, hdr.gen, &res, sizeof(res));
                break;
            }
            case PROBE_CMD_SWEEP: {
                if (payload.size() < sizeof(ProbeSweepHeader)) break;
                ProbeSweepHeader sh{};
                std::memcpy(&sh, payload.data(), sizeof(sh));
                size_t rem = payload.size() - sizeof(ProbeSweepHeader);
                size_t cnt = rem / sizeof(CachedServerEntry);
                std::vector<CachedServerEntry> targets(cnt);
                if (cnt > 0) {
                    std::memcpy(targets.data(), payload.data() + sizeof(ProbeSweepHeader),
                                cnt * sizeof(CachedServerEntry));
                }
                StartSweep(std::move(targets), hdr.gen, sh.pps, sh.workers, sh.queryCat, (sh.flags & 1) != 0);
                break;
            }
            case PROBE_CMD_ADD_TARGETS: {
                size_t cnt = payload.size() / sizeof(CachedServerEntry);
                if (cnt == 0) break;
                std::vector<CachedServerEntry> extra(cnt);
                std::memcpy(extra.data(), payload.data(), cnt * sizeof(CachedServerEntry));

                std::shared_ptr<HelperSweepCtx> cur;
                {
                    std::lock_guard<std::mutex> lk(g_sweepMtx);
                    cur = g_curSweep;
                }
                if (cur && cur->gen == hdr.gen && cur->running.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> wlk(cur->workMtx);
                    for (const auto& e : extra) {
                        uint64_t k = MakeAddrKey(e.ipNet, e.portHost);
                        if (cur->queuedKeys.insert(k).second) {
                            cur->targets.push_back(e);
                        }
                    }
                } else if (g_activeGen.load(std::memory_order_acquire) == hdr.gen) {
                    StartSweep(std::move(extra), hdr.gen, 350, 2, CAT_INTERNET, false);
                }
                break;
            }
            case PROBE_CMD_ADDR: {
                if (payload.size() < sizeof(ProbeAddrReq)) break;
                ProbeAddrReq req{};
                std::memcpy(&req, payload.data(), sizeof(req));
                if (addrThread.joinable()) addrThread.join();
                addrThread = std::thread(RunAddrProbe, req.ipNet, req.explicitPort, hdr.gen);
                break;
            }
            case PROBE_CMD_STOP: {
                g_activeGen.fetch_add(1, std::memory_order_acq_rel);
                break;
            }
            case PROBE_CMD_QUIT: {
                g_shutdown.store(true, std::memory_order_release);
                g_activeGen.fetch_add(1, std::memory_order_acq_rel);
                break;
            }
        }
    }

    g_shutdown.store(true, std::memory_order_release);
    g_activeGen.fetch_add(1, std::memory_order_acq_rel);
    if (g_sweepThread.joinable()) g_sweepThread.join();
    if (addrThread.joinable()) addrThread.join();
    WSACleanup();
    return 0;
}
