#pragma once
#include <cstdint>
#ifndef TURBO_VERSION
#define TURBO_VERSION "7.0.0"
#endif

namespace updates {
enum class Phase { Idle, Checking, Current, Available, Downloading, Ready, Scheduled, Later, Skipped, Offline, Limited, Invalid, Failed, Unmanaged, Reverted, Installed, Recovering, Cancelled };
enum class Action { Check, ToggleAuto, ToggleExperimental, Download, Later, Skip, AfterExit, Restart, Cancel };
struct View {
    Phase phase=Phase::Idle;
    bool automatic=true, experimental=false;
    const char* current=TURBO_VERSION;
    char version[98]{}, date[16]{}, notes[8193]{};
    uint64_t size=0;
};
#ifdef TURBO_UPDATES
bool notify() noexcept;
uint64_t revision() noexcept;
View view() noexcept;
bool request(Action action) noexcept;
void poll() noexcept;
#else
inline bool notify() noexcept { return false; }
inline uint64_t revision() noexcept { return 0; }
inline View view() noexcept { return {}; }
inline bool request(Action) noexcept { return false; }
inline void poll() noexcept {}
#endif
}
