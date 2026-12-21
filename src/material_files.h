#pragma once
#include <cstdint>
#include <cstring>
#include <string_view>
#include <memory>
#include <new>

// Repeated metadata queries during one synchronous CacheUsedMaterials call.
// Never reuse a file handle, a successful open or a failed open. Keep all
// cache state on the issuing thread. Caller supplies the mount/write epoch.
namespace matfiles {
enum Query : uint8_t { Exists, Time };
struct Window {
    struct Slot {
        uint64_t stamp;
        unsigned generation;
        long result;
        uint16_t len;
        uint8_t query,path;
        char name[240];
    };
    static inline thread_local Window* current=nullptr;
    Window* parent;
    std::unique_ptr<Slot[]> slots;
    static constexpr size_t count=1024;
    unsigned probes=0,hits=0;
    explicit Window(bool enabled):parent(current) {current=enabled ? this : nullptr;}
    ~Window() {current=parent;}
    Window(const Window&)=delete;
    template<class Lookup>
    long get(Query q,const char* name,const char* path,unsigned epoch,uint64_t now,Lookup lookup) {
        if (!name || (path && std::strcmp(path,"GAME"))) return lookup();
        const std::string_view s(name);
        if (s.size()>=240 || !(s.starts_with("materials/") || s.starts_with("materials\\")) ||
            !(s.ends_with(".vmt") || s.ends_with(".vtf")) ||
            s.find("..")!=s.npos || s.find_first_of(":*?")!=s.npos) return lookup();
        ++probes;
        if (!slots) {
            slots.reset(new(std::nothrow) Slot[count]{});
            if (!slots) return lookup();
        }
        const auto k=std::hash<std::string_view>{}(s)^(q*113u)^(path ? 491u : 0);
        auto& cell=slots[k&(count-1)];
        if (cell.len==s.size() && cell.generation==epoch && cell.query==q &&
            cell.path==bool(path) && now-cell.stamp<32 && !memcmp(cell.name,name,s.size())) {
            ++hits;
            return cell.result;
        }
        const long result=lookup();
        // A missing material can arrive during this very call.
        if (result<=0) return result;
        cell.generation=epoch;
        cell.query=q;
        cell.path=bool(path);
        cell.stamp=now;
        cell.result=result;
        cell.len=uint16_t(s.size());
        memcpy(cell.name,name,s.size());
        return result;
    }
};
}
