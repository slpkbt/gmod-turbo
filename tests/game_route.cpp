// Run from an isolated build directory. Only loopback targets are queried.
#undef NDEBUG
#include "../src/server_browser_turbo.cpp"
#include <cassert>

TurboConfig g_cfg{};
TurboStats g_stats{};
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*, ...) {}
void FastJoin_OnConnectStart(const char*) {}

int main() {
    g_cfg.server_browser_game_route_only = true;
    EnsureWsaInit();
    assert(!EnsureHelperStarted());
    SOCKET server = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(server != INVALID_SOCKET);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    int size = sizeof(addr);
    assert(getsockname(server, reinterpret_cast<sockaddr*>(&addr), &size) == 0);
    DWORD timeout = 2000;
    assert(setsockopt(server, SOL_SOCKET, SO_RCVTIMEO,
                      reinterpret_cast<char*>(&timeout), sizeof(timeout)) == 0);
    std::thread responder([&] {
        sockaddr_in peer{};
        int len = sizeof(peer);
        char buf[128];
        assert(recvfrom(server, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&peer), &len) > 0);
        const char info[] = "\xff\xff\xff\xffI\x11" "mock\0gm_flatgrass\0garrysmod\0Sandbox\0"
                            "\xa0\x0f\x01\x20\x00" "dw\0\x01" "2026.01.01";
        sendto(server, info, sizeof(info), 0, reinterpret_cast<sockaddr*>(&peer), len);
    });
    // Enough targets to trigger both the normal route selection and low-hit fallback.
    std::vector<CachedServerEntry> targets(100, {addr.sin_addr.s_addr, ntohs(addr.sin_port), 1, CAT_INTERNET, 0});
    g_queryGen = 1;
    RunSweepCoordinator(targets, 1, CAT_INTERNET, false, false);
    responder.join();
    assert(g_readyQueue.size() == 1 && g_readyQueue.front().map == "gm_flatgrass");
    assert(!g_helperAlive && !g_useHelperProbe && !g_cachedRouteTick);
    g_readyQueue.clear();
    closesocket(server);
    RunSweepCoordinator(targets, 1, CAT_INTERNET, false, false);
    assert(g_readyQueue.empty() && !g_helperAlive && !g_useHelperProbe);
}
