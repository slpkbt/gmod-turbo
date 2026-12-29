#pragma once
#include <algorithm>

// LuaJIT still collects automatically. Only pace Turbo's extra work.
// Heap growth is net of automatic collections, not an allocation counter.
struct GcPacing {
    void* state = nullptr;
    int previous = 0, pending = 0, baseline = 0;
    struct Plan { int steps, kb, us; };

    Plan sample(void* L, int heapKb, bool fast, int limitUs) {
        const Plan ceiling = fast ? Plan{16, 16, std::clamp(limitUs, 50, 1200)}
                                  : Plan{2, 8, std::clamp(limitUs, 50, 150)};
        if (!L || heapKb <= 0) {
            *this = {};
            return L ? ceiling : Plan{};
        }
        if (state != L || heapKb < previous) {
            state = L;
            baseline = previous = heapKb;
            pending = 0;
            return {};
        }
        const int delta = heapKb - previous;
        pending += std::min(256, delta);
        previous = heapKb;
        if (pending < 32) return {};
        const int growth = pending;
        pending = 0;
        // A busy RP client can allocate 256 KiB every frame. Reserve
        // the full supplemental budget for a burst or sustained growth.
        if (delta >= 2048 || heapKb-baseline >= 8192) return ceiling;
        return {std::min(fast ? 4 : 2, growth / 32), ceiling.kb,
                std::min(ceiling.us, growth >= 128 ? 110 : 90)};
    }
};
