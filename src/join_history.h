#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// A hint describes only what to read into the OS cache. Never use it to
// decide which addons to mount, which scripts to execute or what to download.
namespace joinplan {
using FileId=std::array<uint8_t,20>;
inline constexpr size_t maxLua=4096,maxGma=256,maxServers=8;
struct Plan {
    uint64_t server=0;
    std::vector<FileId> lua;
    std::vector<uint64_t> addons;
    bool empty() const {return lua.empty() && addons.empty();}
};
inline uint64_t key(std::string_view addr) {
    if (addr.empty() || addr.size()>255) return 0;
    uint64_t k=14695981039346656037ULL;
    for (uint8_t c:addr) {
        if (c<=32 || c>=127) return 0;
        if (c>='A' && c<='Z') c+='a'-'A';
        k=(k^c)*1099511628211ULL;
    }
    return k;
}
inline std::wstring filename(const FileId& id) {
    constexpr wchar_t hex[]=L"0123456789abcdef";
    std::wstring s(44,0);
    for (size_t i=0;i<id.size();++i) {
        s[2*i]=hex[id[i]>>4];
        s[2*i+1]=hex[id[i]&15];
    }
    s.replace(40,4,L".lua");
    return s;
}
using Plans=std::vector<Plan>;
inline Plan select(Plans plans,uint64_t id) {
    for (auto& p:plans)
        if (!id || id==p.server) return std::move(p);
    return {};
}
inline Plans update(Plans plans, Plan newer) {
    if (newer.empty()) return plans;
    std::erase_if(plans,[&](const Plan& old){return old.server==newer.server;});
    if (plans.size()>=maxServers) plans.resize(maxServers-1);
    plans.insert(plans.begin(),std::move(newer));
    return plans;
}
inline constexpr uint32_t magic=0x314a5447;
inline Plans read(const std::wstring& path) {
    FILE* f=_wfopen(path.c_str(),L"rb");
    if (!f) return {};
    struct Guard {FILE* f; ~Guard(){fclose(f);}} guard{f};
    auto get=[&](auto& v){return fread(&v,sizeof(v),1,f)==1;};
    uint32_t sig=0,n=0;
    if (!get(sig) || sig!=magic || !get(n) || n>maxServers) return {};
    Plans result(n);
    for (auto& p:result) {
        uint32_t l=0,a=0;
        if (!get(p.server) || !get(l) || !get(a) || l>maxLua || a>maxGma || !(l+a)) return {};
        p.lua.resize(l);
        p.addons.resize(a);
        if ((l && fread(p.lua.data(),sizeof(FileId),l,f)!=l) ||
            (a && fread(p.addons.data(),sizeof(uint64_t),a,f)!=a)) return {};
    }
    if (fgetc(f)!=EOF || ferror(f)) return {};
    return result;
}
inline bool write(const std::wstring& path,const Plans& plans) {
    if (plans.empty() || plans.size()>maxServers) return false;
    for (auto& p:plans)
        if (p.empty() || p.lua.size()>maxLua || p.addons.size()>maxGma) return false;
    const auto tmp=path+L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
    FILE* f=_wfopen(tmp.c_str(),L"wb");
    if (!f) return false;
    auto put=[&](auto v){return fwrite(&v,sizeof(v),1,f)==1;};
    bool ok=put(magic) && put(uint32_t(plans.size()));
    for (auto& p:plans) {
        ok=ok && put(p.server) && put(uint32_t(p.lua.size())) && put(uint32_t(p.addons.size()));
        if (!p.lua.empty()) ok=ok && fwrite(p.lua.data(),sizeof(FileId),p.lua.size(),f)==p.lua.size();
        if (!p.addons.empty()) ok=ok && fwrite(p.addons.data(),sizeof(uint64_t),p.addons.size(),f)==p.addons.size();
    }
    return fclose(f)==0 && ok && MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING);
}

// The engine callbacks collect small fixed-width IDs. File I/O is confined
// to the join workers and the existing low priority watcher.
class Recorder {
    std::mutex lock;
    Plan current,pending;
    bool active=false;
    std::atomic<bool> dirty{false};
public:
    void begin(uint64_t id,bool enabled) {
        std::lock_guard guard(lock);
        current={};
        current.server=id;
        active=enabled;
    }
    void scripts(std::vector<FileId> ids) {
        std::lock_guard guard(lock);
        if (!active) return;
        const auto n=std::min(maxLua-current.lua.size(),ids.size());
        if (!n) return;
        if (current.lua.empty() && n==ids.size()) current.lua=std::move(ids);
        else current.lua.insert(current.lua.end(),ids.begin(),ids.begin()+n);
    }
    void workshop(const std::vector<uint64_t>& ids) {
        std::lock_guard guard(lock);
        if (active && current.addons.empty())
            current.addons.assign(ids.begin(),ids.begin()+std::min(ids.size(),maxGma));
    }
    void finish() {
        std::lock_guard guard(lock);
        if (!active || current.empty()) return;
        active=false;
        pending=std::move(current);
        dirty.store(true,std::memory_order_release);
    }
    bool flush(const std::wstring& path) {
        if (!dirty.load(std::memory_order_acquire)) return false;
        Plan fresh;
        {
            std::lock_guard guard(lock);
            if (!dirty.exchange(false)) return false;
            fresh=std::move(pending);
        }
        std::sort(fresh.lua.begin(),fresh.lua.end());
        fresh.lua.erase(std::unique(fresh.lua.begin(),fresh.lua.end()),fresh.lua.end());
        return write(path,update(read(path),std::move(fresh)));
    }
    bool ready() const {return dirty.load(std::memory_order_acquire);}
};
inline Recorder recorder;
inline std::wstring historyPath(std::wstring root) {
    return root+L"\\garrysmod\\cache\\gmodturbo_joins.bin";
}
inline std::wstring gameRoot(std::wstring moduleDir) {
    for (int i=0;i<2;i++) {
        auto pos=moduleDir.find_last_of(L"\\/");
        if (pos==moduleDir.npos) return {};
        moduleDir.resize(pos);
    }
    return moduleDir;
}
}
