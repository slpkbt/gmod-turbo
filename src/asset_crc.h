#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace asset_crc {
// IEEE CRC-32 as used by GMAD. Only immutable bytes reach the thread pool.
// A short first block allows the same fixed-length combine for all later ones.
constexpr size_t block = 256 * 1024;
constexpr size_t limit = 64 * 1024 * 1024;
struct Tables {
    uint32_t slice[8][256]{};
    uint32_t shift[4][256]{};
    uint32_t step(uint32_t v) const { return (v>>8)^slice[0][v&255]; }
    Tables() {
        for (unsigned i=0;i<256;i++) {
            uint32_t v=i;
            for (int j=0;j<8;j++) v=(v>>1)^((v&1)?0xedb88320u:0u);
            slice[0][i]=v;
        }
        for (int j=1;j<8;j++)
            for (unsigned i=0;i<256;i++) slice[j][i]=step(slice[j-1][i]);
        // Compose the standard zero-byte shift by repeated squaring.
        uint32_t columns[32], next[32];
        for (int i=0;i<32;i++) columns[i]=step(1u<<i);
        auto apply=[&](uint32_t x) {
            uint32_t out=0;
            for (unsigned i=0;x;++i,x>>=1) if (x&1) out^=columns[i];
            return out;
        };
        for (size_t n=1;n<block;n*=2) {
            for (int i=0;i<32;i++) next[i]=apply(columns[i]);
            std::memcpy(columns,next,sizeof(next));
        }
        for (int i=0;i<4;i++)
            for (uint32_t a=0;a<256;a++) shift[i][a]=apply(a<<(8*i));
    }
    uint32_t append(uint32_t v,uint32_t part) const {
        return part^shift[0][v&255]^shift[1][(v>>8)&255]^shift[2][(v>>16)&255]^shift[3][v>>24];
    }
    uint32_t serial(const unsigned char* p,size_t size) const {
        uint32_t v=~0u;
        while (size>=8) {
            uint32_t a,b;
            std::memcpy(&a,p,4);
            std::memcpy(&b,p+4,4);
            a^=v;
            v=slice[7][a&255]^slice[6][(a>>8)&255]^slice[5][(a>>16)&255]^slice[4][a>>24]
             ^slice[3][b&255]^slice[2][(b>>8)&255]^slice[1][(b>>16)&255]^slice[0][b>>24];
            p+=8;
            size-=8;
        }
        while (size--) v=step(v^*p++);
        return ~v;
    }
};
inline const Tables table;
struct Batch {
    const unsigned char* data;
    size_t first,count;
    uint32_t results[limit/block];
    std::atomic<unsigned> next{0};
    std::atomic<unsigned> background{0};

    void drain(bool worker) {
        unsigned done=0;
        for (;;) {
            unsigned i=next.fetch_add(1,std::memory_order_relaxed);
            if (i>=count) break;
            results[i]=i ? table.serial(data+first+(i-1)*block,block) : table.serial(data,first);
            ++done;
        }
        if (worker) background.fetch_add(done,std::memory_order_release);
    }
    static void CALLBACK run(PTP_CALLBACK_INSTANCE,void* ctx,PTP_WORK) {
        static_cast<Batch*>(ctx)->drain(true);
    }
};
inline uint32_t checksum(const unsigned char* bytes,size_t n,unsigned helpers,unsigned& offloaded) {
    offloaded=0;
    if (!helpers || n<4*block || n>limit) return table.serial(bytes,n);
    Batch batch{bytes,(n-1)%block+1,(n-1)/block+1,{}};
    auto work=CreateThreadpoolWork(Batch::run,&batch,nullptr);
    if (!work) return table.serial(bytes,n);
    for (unsigned i=0;i<helpers && i<4;++i) SubmitThreadpoolWork(work);
    batch.drain(false);
    // No queued work may outlive the Lua string on the caller's stack.
    WaitForThreadpoolWorkCallbacks(work,TRUE);
    CloseThreadpoolWork(work);
    offloaded=batch.background.load(std::memory_order_acquire);
    uint32_t crc=batch.results[0];
    for (size_t i=1;i<batch.count;++i) crc=table.append(crc,batch.results[i]);
    return crc;
}
}
