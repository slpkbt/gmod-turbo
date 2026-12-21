#include "../src/lua_ahead.h"
#include <thread>
#include <cassert>
#include <cstdio>

int main(int argc,char** argv) {
    LuaAhead cache;
    auto gen=cache.reset();
    assert(!cache.stage(gen,nullptr,0));
    unsigned char bad[46]{};
    assert(!cache.stage(gen,bad,sizeof bad));
    assert(argc>=2);
    for(int i=1;i<argc;i++) {
        auto file=fopen(argv[i],"rb");
        assert(file);
        uint8_t b[65536];
        const size_t n=fread(b,1,sizeof(b),file);
        assert(n>45 && n<sizeof(b));
        fclose(file);
        std::vector<uint8_t> baseline;
        assert(DecodeLzmaMemory(b+32,n-32,baseline));
        std::atomic<unsigned> accepted=0;
        auto stage=[&]{if (cache.stage(gen,b,n)) ++accepted;};
        std::thread w1(stage),w2(stage);
        stage();
        w1.join(); w2.join();
        assert(accepted==1);
        // A changed payload with the same prefix, size and filename must miss.
        b[n-1]^=1;
        assert(!cache.findExact(b+32,n-32));
        b[n-1]^=1;
        auto result=cache.findExact(b+32,n-32);
        assert(result && *result==baseline && result==cache.findExact(b+32,n-32));
        auto next=cache.reset();
        assert(*result==baseline && cache.used==0);
        assert(!cache.stage(gen,b,n));
        assert(!cache.findExact(b+32,n-32));
        gen=next;
        cache.used=LuaAhead::budget;
        assert(!cache.stage(gen,b,n));
        gen=cache.reset();
    }
    printf("Lua files %d exact decoding, duplicates, limits, stale sessions and changed payloads passed\n",argc-1);
}
