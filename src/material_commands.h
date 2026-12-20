#pragma once
#include <cstdint>
#include <cstring>
#include <atomic>

namespace material {
inline int queueMode(bool requested, bool dxvk, unsigned fastCores) {
    return requested && dxvk && fastCores >= 4 ? 2 : -1;
}

// Reserve the first two preferred slots for the game and render threads.
// On larger CPUs prefer separate slots for command submission and studio jobs.
inline unsigned workerSlot(unsigned cores, unsigned index, bool submit) {
    if (cores <= 2) return cores ? index % cores : 0;
    if (cores < 6) return 2 + index % (cores - 2);
    const unsigned submitSlots = cores >= 8 ? 2u : 1u;
    const unsigned firstModel = 2 + submitSlots;
    return submit ? 2 + index % submitSlots : firstModel + index % (cores - firstModel);
}

// Generate one contiguous command. Preserve interior registers, bitwise
// float values and the return code from the device. Do not split a write.
template<unsigned N, class Submit>
inline int32_t upload(uint32_t (&cache)[N][4], uint8_t (&valid)[N],
                      unsigned start, const float* data, unsigned count,
                      bool trim, bool& skipped, Submit submit) {
    skipped = false;
    if (!data || !count || start >= N || count > N-start)
        return submit(start, data, count);
    auto equal = [&](unsigned i) {
        return valid[start+i] && !std::memcmp(cache[start+i],data+4*i,16);
    };
    unsigned lo=0, hi=count;
    while (lo<hi && equal(lo)) ++lo;
    if (lo==hi) {
        skipped = true;
        return 0;
    }
    if (trim) {
        while (hi>lo+1 && equal(hi-1)) --hi;
    } else lo=0;
    const unsigned first=start+lo, size=hi-lo;
    const float* source=data+4*lo;
    const int32_t hr=submit(first,source,size);
    if (hr>=0) {
        std::memcpy(cache[first],source,size*16);
        std::memset(valid+first,1,size);
    } else {
        std::memset(valid+first,0,size);
    }
    return hr;
}

// D3D state is shared, but cached copies must never be written by two
// producers. Keep one snapshot per thread and a unique ownership epoch.
// No locks or atomic writes on a stream of uncontended material commands.
class CommandEpoch {
    std::atomic<uint64_t> current{1};
public:
    std::atomic<bool> recording{false};
    void invalidate() { current.fetch_add(1,std::memory_order_acq_rel); }
    struct Use {
        CommandEpoch& epoch;
        uint64_t token;
        bool changed;
        Use(CommandEpoch& e,uint64_t& local) : epoch(e),token(local),
            changed(!local || local!=e.current.load(std::memory_order_acquire)) {
            if (changed) token=local=e.current.fetch_add(1,std::memory_order_acq_rel)+1;
        }
        Use(const Use&)=delete;
        ~Use() {
            // A foreign submit overlapped this driver call. Neither producer
            // may rely on the order of completion for the next cache hit.
            if (token!=epoch.current.load(std::memory_order_acquire)) epoch.invalidate();
        }
    };
};

// Only batch on the thread already observed presenting. Other producers
// keep the original atomic path. No sharing of per-device state here.
struct Counters {
    bool presenting = false;
    uint64_t draws=0, states=0, skippedStates=0, constants=0, skippedConstants=0,
             resources=0, skippedResources=0;
    inline void add(uint64_t& local, std::atomic<uint64_t>& global) {
        if (presenting) ++local;
        else global.fetch_add(1,std::memory_order_relaxed);
    }
    template<class Stats>
    void flush(Stats& stats) {
        auto commit=[](auto& total, uint64_t& value) {
            if (value) total.fetch_add(value,std::memory_order_relaxed);
            value=0;
        };
        commit(stats.draw_calls,draws);
        commit(stats.state_calls_total,states);
        commit(stats.state_calls_filtered,skippedStates);
        commit(stats.const_calls_total,constants);
        commit(stats.const_calls_filtered,skippedConstants);
        commit(stats.res_calls_total,resources);
        commit(stats.res_calls_filtered,skippedResources);
        presenting=true;
    }
};
}
