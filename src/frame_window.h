#pragma once
#include "frame_profile.h"
#include <cmath>

namespace frame {
// Single ordered Present producer and one existing background consumer.
// If the consumer is delayed, it keeps ownership. The producer can discard
// a telemetry interval but cannot block the renderer or grow the buffer.
struct Window {
    Distribution samples;
    Profile profile;
    double fps{}, mean{}, peak{}, draws{}, states{}, constants{};
    DWORD present{};
    bool log{}, clipped{};
    uint64_t sequence{};
};
class Mailbox {
    std::atomic<bool> ready{false};
    Window slot;
public:
    static constexpr size_t limit=65536;
    std::atomic<uint64_t> drops{0};
    void prepare(Window& producer) {
        slot.samples.ms.reserve(limit);
        producer.samples.ms.reserve(limit);
    }
    static void push(Window& w,double ms) {
        if (w.samples.ms.size()<limit) w.samples.ms.push_back(ms);
        else w.clipped=true;
    }
    bool submit(Window& w) {
        bool sent=!ready.load(std::memory_order_acquire);
        if (sent) {
            std::swap(slot,w);
            ready.store(true,std::memory_order_release);
        } else drops.fetch_add(1,std::memory_order_relaxed);
        w.samples.ms.clear();
        w.clipped=false;
        return sent;
    }
    template<class Process>
    bool consume(Process process) {
        if (!ready.load(std::memory_order_acquire)) return false;
        process(slot);
        ready.store(false,std::memory_order_release);
        return true;
    }
};
struct Tails {
    double low1{},low01{},p50{},p95{},p99{},p999{};
    size_t count[5]{};
    explicit Tails(Distribution& d,double fallback) {
        auto& ms=d.ms;
        low1=low01=fallback;
        if (ms.empty()) return;
        std::sort(ms.begin(),ms.end());
        auto n=ms.size();
        auto low=[&](size_t denom) {
            const size_t k=(n+denom-1)/denom;
            double total=0;
            for(size_t i=n-k;i<n;++i) total+=ms[i];
            return total>0 ? 1000.*k/total : fallback;
        };
        low1=low(100); low01=low(1000);
        p50=(ms[(n-1)/2]+ms[n/2])*.5;
        p95=d.percentile(95); p99=d.percentile(99);
        p999=ms[(n*999+999)/1000-1];
        constexpr double limits[]={16.67,33.33,50,100,250};
        for(unsigned i=0;i<5;++i)
            count[i]=size_t(ms.end()-std::upper_bound(ms.begin(),ms.end(),limits[i]));
    }
};
}
