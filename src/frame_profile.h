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
// Sample complete main-thread passes, including blocked time. Charge
// nested engine callbacks only to their innermost measured stage.
enum Pass { Model, Player, Scripted, Bones, Animation, Interpolation, Think,
            Shadows, StaticDraw, Particle, PassCount };
inline std::atomic<uint64_t> passTicks[PassCount]{};
inline std::atomic<unsigned> depthRasterSplit{0},depthSplit{0},depthStarts{0},depthHits{0},depthOverlap{0},projectionHits{0},earlyBoxes{0};
inline std::atomic<unsigned> poseQueued{0}, poseHits{0}, passes{0};
inline std::atomic<unsigned> workerCommands{0}, nativeCommands{0}, packetHits{0};
inline std::atomic<unsigned> measured{0}, workerBoxes{0};
inline std::atomic<DWORD> owner{0};
inline thread_local bool sampling = false;
inline void beginPass(uint64_t frameId) {
    if (enabled.load(std::memory_order_relaxed)) passes.fetch_add(1,std::memory_order_relaxed);
    sampling = enabled.load(std::memory_order_relaxed) &&
               GetCurrentThreadId() == owner.load(std::memory_order_relaxed) &&
               ((frameId * 0x9E3779B97F4A7C15ULL) >> 60) == 0;
    if (sampling) measured.fetch_add(1, std::memory_order_relaxed);
}
struct PassTimer {
    static inline thread_local PassTimer* active = nullptr;
    PassTimer* parent;
    Pass stage;
    uint64_t start = 0, nested = 0;
    explicit PassTimer(Pass p) : stage(p) {
        if (!sampling) return;
        parent = active;
        active = this;
        start = now();
    }
    ~PassTimer() {
        if (!start) return;
        auto duration = now() - start;
        active = parent;
        if (parent) parent->nested += duration;
        passTicks[stage].fetch_add(duration - nested, std::memory_order_relaxed);
    }
};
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
// Harvest on the producer at the interval boundary. Formatting and sorting
// remain on the watcher. A delayed consumer must never read the next AB mode.
struct Profile {
    int ab=-1;
    bool active=false;
    uint64_t totals[Count]{}, passTicks[PassCount]{};
    unsigned measured{}, workerBoxes{}, passes{}, poseQueued{}, poseHits{}, depthStarts{}, depthHits{}, projectionHits{}, earlyBoxes{}, depthOverlap{}, depthSplit{}, depthRasterSplit{}, nativeCommands{}, workerCommands{}, packetHits{}, parallelFrames{}, bandFrames{}, propBatches{};
    void finish() {
        active=frame::enabled.load(std::memory_order_relaxed);
        ab=frame::experiment.load(std::memory_order_relaxed);
        auto drain=[](auto& x){return x.exchange(0,std::memory_order_relaxed);};
        for(unsigned i=0;i<Count;++i)totals[i]=drain(frame::totals[i]);
        for(unsigned i=0;i<PassCount;++i)passTicks[i]=drain(frame::passTicks[i]);
        measured=drain(frame::measured);
        workerBoxes=drain(frame::workerBoxes);
        passes=drain(frame::passes);
        poseQueued=drain(frame::poseQueued);
        poseHits=drain(frame::poseHits);
        depthStarts=drain(frame::depthStarts);
        depthHits=drain(frame::depthHits);
        projectionHits=drain(frame::projectionHits);
        earlyBoxes=drain(frame::earlyBoxes);
        depthOverlap=drain(frame::depthOverlap);
        depthSplit=drain(frame::depthSplit);
        depthRasterSplit=drain(frame::depthRasterSplit);
        nativeCommands=drain(frame::nativeCommands);
        workerCommands=drain(frame::workerCommands);
        packetHits=drain(frame::packetHits);
        parallelFrames=drain(frame::parallelFrames);
        bandFrames=drain(frame::bandFrames);
        propBatches=drain(frame::propBatches);
    }
};
inline void report(const Profile& p, const Distribution& samples, double frequency, DWORD mainId, DWORD presentId) {
    const unsigned windows = p.measured;
    const auto boxes = p.workerBoxes;
    const auto count = p.passes, queued = p.poseQueued, hits = p.poseHits;
    double pass[PassCount]{};
    for (int i=0; i<PassCount; ++i) {
        const auto ticks = p.passTicks[i];
        if (windows) pass[i] = ticks * 1000.0 / frequency / windows;
    }
    if (windows && p.active)
        TurboLog("SOURCE | sampled=%u main ms/pass model=%.3f player=%.3f scripted=%.3f bones=%.3f anim=%.3f interp=%.3f think=%.3f shadows=%.3f static=%.3f particles=%.3f | workerPropBoxes=%u passes=%u poseJobs=%u poseHits=%u earlyDepth=%u depthUsed=%u projectUsed=%u earlyBoxes=%u overlappingDepth=%u splitDepth=%u splitRaster=%u nativeCommands=%u workerCommands=%u packetHits=%u",
            windows,pass[Model],pass[Player],pass[Scripted],pass[Bones],pass[Animation],
            pass[Interpolation],pass[Think],pass[Shadows],pass[StaticDraw],pass[Particle],boxes,count,queued,hits,p.depthStarts,p.depthHits,p.projectionHits,p.earlyBoxes,p.depthOverlap,p.depthSplit,p.depthRasterSplit,p.nativeCommands,p.workerCommands,p.packetHits);
    double avg[Count]{};
    for (int i = 0; i < Count; ++i) {
        auto ticks = p.totals[i];
        if (!samples.ms.empty()) avg[i] = ticks * 1000.0 / frequency / samples.ms.size();
    }
    auto projected = p.parallelFrames;
    auto bands = p.bandFrames;
    auto batches = p.propBatches;
    if (p.active)
        TurboLog("FRAME | n=%zu main=%lu present=%lu ms p50=%.3f p95=%.3f p99=%.3f | ms/frame cycle=%.4f project=%.4f raster=%.4f join=%.4f props=%.4f present=%.4f parallel=%u bands=%u batches=%u ab=%d gc=%.4f",
            samples.ms.size(), mainId, presentId, samples.percentile(50), samples.percentile(95),
            samples.percentile(99), avg[Cycle], avg[Project], avg[Raster], avg[Join], avg[Props], avg[Present], projected, bands, batches, p.ab, avg[Gc]);
}
}
