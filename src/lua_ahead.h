#pragma once
#include "../third_party/lzma/LzmaDec.h"
#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>
#include <string>
#include <string_view>
#include <unordered_map>

inline void* SzAllocMem(ISzAllocPtr, size_t size) { return std::malloc(size); }
inline void  SzFreeMem(ISzAllocPtr, void* addr)   { std::free(addr); }
inline const ISzAlloc g_lzmaAlloc = { SzAllocMem, SzFreeMem };

inline bool DecodeLzmaMemory(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    if (!src || srcLen <= 13) return false;
    if (src[0] >= 225) return false; // Invalid LZMA props byte (matches client.dll 0x3c4a94)
    uint32_t dictSize = static_cast<uint32_t>(src[1]) | (static_cast<uint32_t>(src[2]) << 8) |
                        (static_cast<uint32_t>(src[3]) << 16) | (static_cast<uint32_t>(src[4]) << 24);
    if (dictSize < 4096) return false;

    uint64_t uncompSize = 0;
    std::memcpy(&uncompSize, src + 5, 8);
    if (uncompSize == 0 || uncompSize > (4ULL * 1024ULL * 1024ULL)) return false;

    out.resize(static_cast<size_t>(uncompSize));
    SizeT dstLen = static_cast<SizeT>(uncompSize);
    SizeT inLen  = static_cast<SizeT>(srcLen - 13);
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    SRes res = LzmaDecode(out.data(), &dstLen, src + 13, &inLen,
                          src, LZMA_PROPS_SIZE, LZMA_FINISH_END, &status, &g_lzmaAlloc);
    if (res != SZ_OK || dstLen != static_cast<SizeT>(uncompSize)) {
        out.clear();
        return false;
    }
    return true;
}

// The disk stage never executes scripts. Compressed bytes, not a filename,
// are the lookup key. A miss, changed file or busy lock takes the normal path.
struct LuaAhead {
    struct Hash {
        using is_transparent=void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };
    using Store=std::unordered_map<std::string,std::vector<uint8_t>,Hash,std::equal_to<>>;
    std::mutex mutex;
    Store data;
    size_t used=0;
    std::atomic<uint64_t> gen{0};
    static constexpr size_t budget=64*1024*1024;

    uint64_t reset() {
        Store old;
        std::lock_guard lock(mutex);
        old.swap(data);
        used=0;
        return ++gen;
    }
    bool stage(uint64_t epoch,const uint8_t* file,size_t length) {
        if (gen.load()!=epoch || !file || length<=45 || length>65536) return false;
        uint64_t expected=0;
        std::memcpy(&expected,file+37,8);
        if (!expected || expected>512*1024) return false;
        std::vector<uint8_t> out;
        if (!DecodeLzmaMemory(file+32,length-32,out)) return false;
        std::string key(reinterpret_cast<const char*>(file+32),length-32);
        const auto bytes=key.size()+out.size();
        std::lock_guard lock(mutex);
        if (gen.load()!=epoch || data.size()>=5000 || used+bytes>budget ||
            !data.emplace(std::move(key),std::move(out)).second) return false;
        used+=bytes;
        return true;
    }
    bool take(const uint8_t* src,size_t n,std::vector<uint8_t>& out) {
        if (!src || n<=13 || n>65536-32) return false;
        std::unique_lock lock(mutex,std::try_to_lock);
        if (!lock) return false;
        auto it=data.find(std::string_view(reinterpret_cast<const char*>(src),n));
        if (it==data.end()) return false;
        used-=it->first.size()+it->second.size();
        out=std::move(it->second);
        data.erase(it);
        return true;
    }
};
inline LuaAhead g_luaAhead;
