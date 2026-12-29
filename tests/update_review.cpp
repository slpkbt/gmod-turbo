// Small executable that drives the real updates.cpp watcher against a local test worker.
#include "config.h"
#include "updates.h"

TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH];
uint64_t g_bootAttachTickMs;
void TurboLog(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::puts("");
}

using namespace updates;

bool waitPhase(Phase wanted) {
    const auto end = GetTickCount64() + 12000;
    do {
        poll();
        if (view().phase == wanted) return true;
        Sleep(20);
    } while (GetTickCount64() < end);
    std::printf("wanted %d, got %d\n", int(wanted), int(view().phase));
    return false;
}

int main(int argc, char** argv) {
    if (argc != 2 || !GetCurrentDirectoryW(MAX_PATH, g_moduleDir)) return 1;
    const auto proxy = LoadLibraryW(L"d3d9.dll");
    if (!proxy) return 2;
    const auto version = reinterpret_cast<int(*)()>(GetProcAddress(proxy, "revision"));
    if (!version || version() != 0) return 3;
    g_stats.startupPresents = 30;
    if (!std::strcmp(argv[1], "interrupt")) {
        return waitPhase(Phase::Recovering) ? 0 : 4;
    }
    if (!std::strcmp(argv[1], "cancel")) {
        if (!waitPhase(Phase::Available) || !request(Action::Download) || !waitPhase(Phase::Ready)) return 13;
        if (!request(Action::Cancel) || !waitPhase(Phase::Cancelled) || notify()) return 14;
        return 0;
    }
    if (!std::strcmp(argv[1], "skip")) {
        if (!waitPhase(Phase::Available) || !notify()) return 5;
        const auto offered = view();
        if (std::strcmp(offered.version, "7.1.0") || !offered.size ||
            std::strcmp(offered.notes, "Changes") || std::strcmp(offered.date, "2026-12-29")) return 6;
        return request(Action::Skip) && waitPhase(Phase::Skipped) && !notify() ? 0 : 7;
    }
    if (!std::strcmp(argv[1], "later")) {
        if (!waitPhase(Phase::Skipped) || notify()) return 8;
        if (!request(Action::Check) || !waitPhase(Phase::Available)) return 9;
        return request(Action::Later) && waitPhase(Phase::Later) && !notify() ? 0 : 10;
    }
    if (!std::strcmp(argv[1], "deferred")) {
        return waitPhase(Phase::Later) && !notify() ? 0 : 11;
    }
    return 12;
}
