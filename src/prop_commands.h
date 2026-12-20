#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

// Win64 VEngineModel016 static array ABI. The renderer consumes this list
// synchronously and owns all material binding, lighting, LOD and submission.
// Worker threads receive only copied values and never dereference a handle.
namespace propdraw {
constexpr size_t limit=2048;
struct Command {
    uintptr_t transform, model, renderable, lightingOrigin;
    uint16_t skin, instance;
    uint32_t padding;
};
static_assert(sizeof(Command)==40 && offsetof(Command,skin)==32 && offsetof(Command,instance)==34);

struct Snapshot {
    uintptr_t model;
    uint16_t instance;
    uint8_t skin;
};
inline Command pack(uintptr_t renderable, Snapshot s) {
    return {renderable+0x60,s.model,renderable,renderable+0xdc,s.skin,s.instance,0};
}
template<class T>
inline T field(const void* obj,size_t offset=0) {
    T value;
    std::memcpy(&value,static_cast<const unsigned char*>(obj)+offset,sizeof(T));
    return value;
}
inline Snapshot capture(const void* prop) {
    return {field<uintptr_t>(prop,0x28),field<uint16_t>(prop,0x32),field<uint8_t>(prop,0x36)};
}
using Draw=void (*)(void*,Command*,int,bool);
struct Batch {
    alignas(64) Command commands[limit];
    Snapshot snapshots[limit];
    bool active=false;
    void emit(size_t out,void* handle,Snapshot s) {
        commands[out]=pack(reinterpret_cast<uintptr_t>(handle),s);
    }
    void compact(size_t to,size_t from,size_t count) {
        std::memmove(commands+to,commands+from,count*sizeof(Command));
    }
};

// Every dependency below is version specific. Unknown builds, profiling,
// debug overrides and hardware without the native array path use Source.
struct Backend {
    const unsigned char* image=nullptr;
    void* renderer=nullptr;
    const void* propTable=nullptr;
    Draw submit=nullptr;

    static bool fingerprint(const unsigned char* p,size_t count,uint64_t expected) {
        uint64_t h=14695981039346656037ULL;
        for (size_t i=0;i<count;++i) h=(h^p[i])*1099511628211ULL;
        return h==expected;
    }
    bool bind(HMODULE module,void* model,void* original) {
        *this={};
        if (!module || !model) return false;
        auto* p=reinterpret_cast<const unsigned char*>(module);
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(p);
        if (dos->e_magic!=IMAGE_DOS_SIGNATURE) return false;
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS64*>(p+dos->e_lfanew);
        if (nt->Signature!=IMAGE_NT_SIGNATURE || nt->FileHeader.TimeDateStamp!=0x6b11eb99 ||
            nt->OptionalHeader.SizeOfImage!=0xe34000 || original!=p+0x2228c0 ||
            model!=p+0x4d8080 || field<void*>(model)!=p+0x3cc3b0 ||
            field<void*>(p,0x3cc3b0+22*8)!=p+0x105030 ||
            field<void*>(p,0x3ef3b0+8)!=p+0x223d10 ||
            field<void*>(p,0x3ef3b0+20*8)!=p+0x223ca0) return false;
        if (!fingerprint(p+0x2228c0,0x286,0x252b675da6efdbe1ULL) ||
            !fingerprint(p+0x222e10,0x127,0x2dac93a70f52e0dcULL) ||
            !fingerprint(p+0x224b10,0x16a,0x8a0d330b38b55570ULL) ||
            !fingerprint(p+0x223ca0,0x26,0x3e70e164eda281cfULL) ||
            !fingerprint(p+0x223d10,5,0x86045411bfbb31dcULL) ||
            !fingerprint(p+0x105030,0x12c,0xc15153ab6d8220acULL)) return false;
        image=p;
        renderer=model;
        propTable=p+0x3ef3b0;
        submit=field<Draw>(p,0x3cc3b0+22*8);
        return true;
    }
    static bool exact(const void* parent,int value) {
        if (!parent) return false;
        auto* text=field<const char*>(parent,0x78);
        return (!text || !*text) && field<int>(parent,0x58)==value;
    }
    bool eligible(size_t n) const {
        if (!image || !n || n>limit || field<void*>(image,0x4d8078)!=renderer ||
            field<void*>(renderer)!=image+0x3cc3b0 || field<Draw>(image,0x3cc3b0+22*8)!=submit) return false;
        const auto* profile=field<const void*>(image,0x398c58);
        if (!profile || field<int>(profile,0x100c)) return false;
        // Let the manager initialize and update its distance-fade state.
        const auto* fade=field<const void*>(image,0xd9bdc0);
        if (!fade || !exact(field<void*>(fade,0x38),0) || field<uint8_t>(image,0xd9bdb1)) return false;
        // r_drawstaticprops, specific prop, color, info, fullbright,
        // light origin, stats overlay and pipeline_static_props, respectively.
        static constexpr struct { size_t parent; int value; } checks[]={
            {0xd9bd68,1},{0xd9bbe8,-1},{0xd9ba68,0},{0xd9bae8,0},
            {0x7e4d08,0},{0x7e2548,0},{0x7e2448,0},{0xd9bb68,1}
        };
        for (auto c:checks) if (!exact(field<void*>(image,c.parent),c.value)) return false;
        void* hw=field<void*>(image,0xdbd1a0);
        if (!hw) return false;
        auto vt=field<void**>(hw);
        using Level=int (*)(void*);
        using Supported=bool (*)(void*);
        return vt && reinterpret_cast<Level>(vt[32])(hw)>=80 &&
            reinterpret_cast<Supported>(vt[41])(hw) && reinterpret_cast<Supported>(vt[42])(hw);
    }
    bool accepts(void* prop) const {
        return prop && field<const void*>(prop)==propTable;
    }
};
}
