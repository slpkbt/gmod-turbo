#pragma once
#include "config.h"
#include <algorithm>
#include <vector>

namespace frame {
enum Stage { Cycle, Project, Raster, Join, Props, Present, Gc, Count };
inline std::atomic<bool> pipeline{true};
inline std::atomic<unsigned> propBatches{0};
inline std::atomic<int> parallel{1};
inline std::atomic<int> experiment{-1};
inline int mode() {
    int overrideMode = experiment.load(std::memory_order_relaxed);
    return overrideMode < 0 ? parallel.load(std::memory_order_relaxed) : overrideMode;
}
// Explicit benchmark only. Warm up in-world for one interval, then ABBA twice.
// Revert the override on disconnect or after eight measured windows.
struct Benchmark {
    int index = -1;
    bool done = false;
    void advance(bool active) {
        if (done) return;
        if (!active) {
            experiment.store(-1);
            index = -1;
            return;
        }
        constexpr int order[] = {0,1,1,0,1,0,0,1};
        if (++index == 8) {
            experiment.store(-1);
            done = true;
            return;
        }
        experiment.store(order[index]);
    }
};
inline Benchmark benchmark;
inline bool compare = false;
inline std::atomic<unsigned> parallelFrames{0}, bandFrames{0};
inline std::atomic<bool> enabled{false};
inline std::atomic<uint64_t> totals[Count]{};
inline uint64_t now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
struct Scope {
    Stage stage;
    uint64_t start;
    explicit Scope(Stage s) : stage(s), start(enabled.load(std::memory_order_relaxed) ? now() : 0) {}
    void finish() {
        if (!start) return;
        totals[stage].fetch_add(now() - start, std::memory_order_relaxed);
        start = 0;
    }
    ~Scope() { finish(); }
};

struct Distribution {
    std::vector<double> ms;
    double percentile(unsigned percent) const {
        return ms.empty() ? 0 : ms[(ms.size() * percent + 99) / 100 - 1];
    }
    double summarize(double fallback) {
        std::sort(ms.begin(), ms.end());
        if (ms.size() < 20) return fallback;
        const size_t n = std::max<size_t>(1, ms.size()/100);
        double sum = 0;
        for (size_t i = ms.size()-n; i < ms.size(); ++i) sum += ms[i];
        return sum > 0 ? 1000.0 * n / sum : fallback;
    }
};
inline void report(const Distribution& samples, double frequency, DWORD mainId, DWORD presentId) {
    double avg[Count]{};
    for (int i = 0; i < Count; ++i) {
        auto ticks = totals[i].exchange(0, std::memory_order_relaxed);
        if (!samples.ms.empty()) avg[i] = ticks * 1000.0 / frequency / samples.ms.size();
    }
    auto projected = parallelFrames.exchange(0, std::memory_order_relaxed);
    auto bands = bandFrames.exchange(0);
    auto batches = propBatches.exchange(0);
    if (enabled.load(std::memory_order_relaxed))
        TurboLog("FRAME | n=%zu main=%lu present=%lu ms p50=%.3f p95=%.3f p99=%.3f | ms/frame cycle=%.4f project=%.4f raster=%.4f join=%.4f props=%.4f present=%.4f parallel=%u bands=%u batches=%u ab=%d gc=%.4f",
            samples.ms.size(), mainId, presentId, samples.percentile(50), samples.percentile(95),
            samples.percentile(99), avg[Cycle], avg[Project], avg[Raster], avg[Join], avg[Props], avg[Present], projected, bands, batches, experiment.load(), avg[Gc]);
}
}
