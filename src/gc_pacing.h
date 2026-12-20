#pragma once
#include <algorithm>

// LuaJIT still collects automatically. Only pace Turbo's extra work.
// Heap growth is net of automatic collections, not an allocation counter.
struct GcPacing {
    void* state = nullptr;
    int previous = 0, pending = 0;
    struct Plan { int steps, kb, us; };

    Plan sample(void* L, int heapKb, bool fast, int limitUs) {
        const Plan ceiling = fast ? Plan{16, 16, std::clamp(limitUs, 150, 1200)}
                                  : Plan{2, 8, 150};
        if (!L || heapKb <= 0) {
            *this = {};
            return L ? ceiling : Plan{};
        }
        if (state != L || heapKb < previous) {
            state = L;
            previous = heapKb;
            pending = 0;
            return {};
        }
        pending += std::min(256, heapKb - previous);
        previous = heapKb;
        if (pending < 32) return {};
        const int growth = pending;
        pending = 0;
        if (growth >= 256) return ceiling;
        return {std::min(ceiling.steps, growth / 32), ceiling.kb,
                std::min(ceiling.us, growth >= 128 ? 180 : 90)};
    }
};
