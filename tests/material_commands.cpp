#include "../src/config.h"
#include "../src/material_commands.h"
#include <cassert>
#include <random>
#include <thread>

template<unsigned N> void checkUpload(bool trim) {
    uint32_t cache[N][4]{}, actual[N][4]{}, expected[N][4]{};
    uint8_t valid[N]{};
    float data[N*4]{};
    unsigned calls=0, offset=0, size=0;
    bool skipped=false, fail=false;
    auto submit=[&](unsigned first,const float* ptr,unsigned count)->int32_t {
        ++calls;
        offset=first;
        size=count;
        if (!ptr || !count || first>=N || count>N-first) return -2;
        if (fail) return -1;
        std::memcpy(actual[first],ptr,count*16);
        return 0;
    };
    auto set=[&](unsigned first,unsigned count) {
        calls=0;
        int32_t result=material::upload(cache,valid,first,data,count,trim,skipped,submit);
        if (!result) {
            std::memcpy(expected[first],data,count*16);
            assert(!std::memcmp(expected,actual,sizeof(actual)));
        }
        assert(calls==(skipped ? 0u : 1u));
        return result;
    };
    assert(set(0,N)==0 && size==N);
    assert(set(0,N)==0 && skipped);
    data[12]=-0.0f;
    assert(set(0,N)==0 && !skipped && offset==(trim?3:0) && size==(trim?1:N));
    uint32_t nan=0x7fc12345;
    std::memcpy(data+28,&nan,4);
    assert(set(0,N)==0 && !skipped);
    assert(set(0,N)==0 && skipped);
    ++nan;
    std::memcpy(data+28,&nan,4);
    fail=true;
    assert(set(0,N)==-1 && !valid[7]);
    fail=false;
    assert(set(0,N)==0 && !skipped);
    assert(set(UINT32_MAX,2)==-2 && offset==UINT32_MAX && size==2);
    assert(set(N-1,2)==-2 && offset==N-1 && size==2);
    assert(set(0,0)==-2);
    assert(material::upload(cache,valid,0,nullptr,1,trim,skipped,submit)==-2);
    std::mt19937 rng(71);
    for(unsigned pass=0;pass<5000;pass++) {
        unsigned first=rng()%N, count=1+rng()%(N-first);
        if (!(pass%31)) std::memset(valid,0,sizeof(valid));
        std::memcpy(data,expected[first],count*16);
        for(unsigned i=0;i<pass%5;i++) data[rng()%(count*4)]=float(rng());
        assert(set(first,count)==0);
    }
}
static void checkHandoff() {
    material::CommandEpoch e;
    uint64_t owner=0,worker=0;
    using Use=material::CommandEpoch::Use;
    { Use first(e,owner); assert(first.changed); }
    { Use same(e,owner); assert(!same.changed); }
    // Complete a material command from another thread inside this one.
    {
        Use held(e,owner);
        assert(!held.changed);
        std::thread other([&]{
            { Use first(e,worker); assert(first.changed); }
            { Use same(e,worker); assert(!same.changed); }
        });
        other.join();
    }
    { Use late(e,worker); assert(late.changed); }
    { Use back(e,owner); assert(back.changed); }
    e.invalidate();
    { Use reset(e,owner); assert(reset.changed); }
    // Alternating producers must always upload after ownership changes.
    std::atomic<unsigned> turn{0};
    auto drive=[&](unsigned id) {
        uint64_t token=0;
        for (unsigned i=id;i<20000;i+=2) {
            while (turn.load(std::memory_order_acquire)!=i) std::this_thread::yield();
            { Use change(e,token); assert(change.changed); }
            { Use cached(e,token); assert(!cached.changed); }
            turn.store(i+1,std::memory_order_release);
        }
    };
    std::thread second(drive,1);
    drive(0);
    second.join();
}

int main() {
    checkHandoff();
    assert(material::queueMode(true,true,6)==2);
    assert(material::queueMode(false,true,6)==-1);
    assert(material::queueMode(true,true,3)==-1);
    assert(material::queueMode(true,false,8)==-1);
    for(unsigned cores=1; cores<=64; ++cores) {
        for(unsigned i=0;i<128;i++) {
            auto submit=material::workerSlot(cores,i,true);
            auto model=material::workerSlot(cores,i,false);
            assert(submit<cores && model<cores);
            if(cores>=4) assert(submit>=2 && model>=2);
            if(cores>=6) assert(submit!=model);
        }
    }
    for(bool trim:{true,false}) {
        checkUpload<224>(trim);
        checkUpload<256>(trim);
    }
    TurboStats stats;
    auto producer=[&] {
        material::Counters c;
        c.add(c.draws,stats.draw_calls);
        c.flush(stats);
        for(unsigned i=0;i<2000;i++) {
            c.add(c.draws,stats.draw_calls);
            c.add(c.constants,stats.const_calls_total);
            if(i%2) c.add(c.skippedConstants,stats.const_calls_filtered);
        }
        c.flush(stats);
        c.flush(stats);
    };
    std::thread other(producer);
    producer();
    other.join();
    assert(stats.draw_calls==4002 && stats.const_calls_total==4000 && stats.const_calls_filtered==2000);
    puts("Material command checks passed");
}
