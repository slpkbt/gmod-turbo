#include "../src/asset_crc.h"
#include <cassert>
#include <cstdio>
#include <vector>
#include <chrono>

static uint32_t reference(const unsigned char* data,size_t n) {
    uint32_t value=~0u;
    while (n--) {
        value^=*data++;
        for (int i=0;i<8;++i) value=value&1 ? (value>>1)^0xedb88320u : value>>1;
    }
    return ~value;
}

int main(int argc,char** argv) {
    using namespace asset_crc;
    unsigned blocks=0;
    assert(table.serial((const unsigned char*)"a",1)==3904355907u);
    assert(table.serial((const unsigned char*)"123456789",9)==0xcbf43926);
    std::vector<unsigned char> data(limit+3);
    uint32_t state=111;
    for (auto& x:data) { state=state*1664525+1013904223; x=state>>24; }
    const size_t lengths[]={0,1,7,8,9,block-1,4*block-1,4*block,4*block+1,6*block+7};
    for (auto n:lengths) {
        auto want=reference(data.data()+1,n);
        for (auto k:{0,1,2,4})
            assert(checksum(data.data()+1,n,k,blocks)==want);
    }
    for (auto n:{limit-1,limit,limit+1}) {
        assert(checksum(data.data(),n,4,blocks)==table.serial(data.data(),n));
        if (n>limit) assert(!blocks);
    }
    puts("CRC reference, tails, limits, unaligned input and serial fallback passed");
    for (int i=1;i<argc;++i) {
        auto* file=fopen(argv[i],"rb");
        assert(file);
        size_t length=fread(data.data(),1,data.size(),file);
        assert(feof(file) && length>4 && !memcmp(data.data(),"GMAD",4));
        fclose(file);
        uint32_t stored;
        memcpy(&stored,data.data()+length-4,4);
        using Clock=std::chrono::steady_clock;
        auto start=Clock::now();
        assert(table.serial(data.data(),length-4)==stored);
        auto split=Clock::now();
        for (unsigned rep=0;rep<5;++rep) assert(checksum(data.data(),length-4,4,blocks)==stored);
        auto end=Clock::now();
        printf("GMAD %zu bytes | serial %.2f ms parallel %.2f ms worker blocks %u\n",length,
            std::chrono::duration<double,std::milli>(split-start).count(),
            std::chrono::duration<double,std::milli>(end-split).count()/5,blocks);
    }
}
