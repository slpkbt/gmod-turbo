#include "../src/frame_window.h"
#include <thread>
#include <cassert>
#include <cstdio>

int main() {
    using namespace frame;
    Mailbox q;
    Window w;
    q.prepare(w);
    enabled=true;
    experiment=1;
    totals[Project]=24;
    measured=8;
    w.profile.finish();
    assert(!totals[Project] && !measured);
    experiment=0;
    measured=9;
    assert(w.profile.ab==1 && w.profile.totals[Project]==24 && w.profile.measured==8);
    enabled=false;
    assert(!q.consume([](Window&){assert(false);}));
    for(int i=1;i<=1000;++i) Mailbox::push(w,i);
    assert(q.submit(w));
    Mailbox::push(w,42);
    assert(!q.submit(w) && q.drops==1 && w.samples.ms.empty());
    assert(q.consume([](Window& sample){
        Tails t(sample.samples,0);
        assert(t.low01==1 && t.low1==1000./995.5 && t.p50==500.5 && t.p999==999);
        assert(t.count[0]==984 && t.count[2]==950 && t.count[4]==750);
    }));
    for (unsigned i=0;i<q.limit+42;i++) Mailbox::push(w,1.);
    assert(w.clipped && w.samples.ms.size()==q.limit);
    assert(q.submit(w) && !w.clipped);
    assert(q.consume([](Window& sample){assert(sample.clipped);}));
    std::atomic<bool> done{false};
    unsigned processed=0;
    std::thread worker([&](){
        auto check=[&](Window& s){
            assert(s.samples.ms.size()==512);
            for (auto x:s.samples.ms) assert(x==double(s.sequence));
            ++processed;
        };
        while (!done.load(std::memory_order_acquire)) q.consume(check);
        q.consume(check);
    });
    for(int i=0;i<20000;++i) {
        for(int k=0;k<512;++k) Mailbox::push(w,double(i));
        w.sequence=i;
        q.submit(w);
    }
    done=true;
    worker.join();
    assert(processed+q.drops.load()==20001);
    printf("PASS 20000 telemetry windows, pressure, quantiles, caps, producer/consumer\n");
    for(unsigned size:{2000u,6000u,24000u,65536u}) {
        std::vector<double> source;
        uint32_t x=10;
        for(unsigned i=0;i<size;++i){ x=x*1664525+1013904223; source.push_back(1.+(x%1300)*.001); }
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        for(int i=0;i<11;++i) {
            w.samples.ms=source;
            auto begin=now();
            volatile double low=w.samples.summarize(0);
            auto end=now();
            w.samples.ms=source;
            auto a=now();
            assert(q.submit(w));
            auto b=now();
            q.consume([](Window& sample){ Tails t(sample.samples,0); assert(t.low1>0); });
            auto c=now();
            printf("%u,%d,%.4f,%.4f,%.4f\n",size,i,1e6*(end-begin)/freq.QuadPart,1e6*(b-a)/freq.QuadPart,1e6*(c-b)/freq.QuadPart);
        }
    }
}
