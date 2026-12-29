#pragma once
#include "boot_vpk.h"
#include <cstdio>
#include <mutex>
#include <unordered_set>

namespace boot4 {
// Only hints for warming local pages. Never use the manifest to redirect
// engine opens, skip validation, or reuse a Source handle with a shared cursor.
constexpr size_t limit=512;
inline std::atomic<bool> recording{false}, pending{false};
inline std::atomic<bool> full{false};
inline std::mutex lock;
inline std::vector<std::string> order;
struct PathHash {
    using is_transparent=void;
    size_t operator()(std::string_view name) const noexcept {return std::hash<std::string_view>{}(name);}
};
inline std::unordered_set<std::string,PathHash,std::equal_to<>> seen;
inline std::atomic<unsigned> hits{0};

inline bool valid(std::string_view p) {
    if (p.empty() || p.size()>220) return false;
    if (!(p.starts_with("resource/") || p.starts_with("materials/") ||
          p.starts_with("lua/") || p.starts_with("html/") || p.starts_with("scripts/"))) return false;
    char prev=0;
    for (char c:p) {
        if (c=='.' || c=='/') {
            if (prev==c) return false;
        } else if (!(c>='a' && c<='z') && !(c>='0' && c<='9') && c!='_' && c!='-') return false;
        prev=c;
    }
    for (std::string_view ext:{".res",".ttf",".otf",".vmt",".vtf",".properties",".lua",".html",".txt",".js",".css",".png"})
        if (p.ends_with(ext)) return true;
    return false;
}
inline void note(const char* raw) noexcept {
    if (!raw || !recording.load(std::memory_order_relaxed) || full.load(std::memory_order_relaxed)) return;
    try {
        char name[220];
        size_t length=0;
        for (;*raw;++raw) {
            if (length==sizeof(name)) return;
            const char c=*raw;
            name[length++]=c=='\\' ? '/' : c>='A' && c<='Z' ? char(c+32) : c;
        }
        const std::string_view p(name,length);
        if (!valid(p)) return;
        std::lock_guard guard(lock);
        if (recording && order.size()<limit && !seen.contains(p)) {
            seen.emplace(p);
            order.emplace_back(p);
            if (order.size()==limit) full.store(true,std::memory_order_relaxed);
        }
    } catch (...) {}
}
inline void finish() {
    if (recording.exchange(false)) pending=true;
}
inline std::wstring manifest(const std::wstring& bin) {return bin+L"\\gmod_turbo_boot_v4.txt";}
inline size_t save(const std::wstring& bin) {
    std::vector<std::string> names;
    {
        std::lock_guard guard(lock);
        order.swap(names);
        seen.clear();
        full.store(false,std::memory_order_relaxed);
    }
    if (names.empty()) return 0;
    auto path=manifest(bin);
    auto tmp=path+L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
    std::string data;
    for (const auto& p:names) { data+=p; data+='\n'; }
    HANDLE f=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (f==INVALID_HANDLE_VALUE) return 0;
    DWORD n=0;
    bool ok=WriteFile(f,data.data(),DWORD(data.size()),&n,nullptr) && n==data.size();
    CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING)) return names.size();
    DeleteFileW(tmp.c_str());
    return 0;
}
inline unsigned parallelism(double ms,unsigned cpus) {
    // Real latency of the initial font batch, including open costs.
    return std::min(std::max(1u,cpus/2),ms>65 ? 2u : ms>8 ? 3u : 6u);
}
inline bool plain(const std::wstring& path) {
    auto a=GetFileAttributesW(path.c_str());
    return a!=INVALID_FILE_ATTRIBUTES && !(a&FILE_ATTRIBUTE_REPARSE_POINT);
}
struct Plan {
    std::wstring base;
    std::unordered_set<std::wstring> unique;
    // Private to this plan. A new boot revalidates every directory.
    std::unordered_map<std::wstring,bool> parents;
    std::unordered_set<std::string> packed;
    std::vector<ahead::Span> jobs;
    uint64_t remaining=32*ahead::MiB;
    explicit Plan(const std::wstring& root):base(root+L"\\garrysmod") {}
    bool plainParents(const std::wstring& path) {
        for (size_t i=base.size();i<path.size();++i) {
            if (path[i]!=L'/') continue;
            auto [entry,first]=parents.try_emplace(path.substr(0,i),false);
            if (first) entry->second=plain(entry->first);
            if (!entry->second) return false;
        }
        return true;
    }
    void add(std::string_view name,bool fromManifest=false) {
        if (!remaining || unique.size()>=768 || !valid(name)) return;
        std::wstring rel(name.begin(),name.end());
        if (!unique.insert(rel).second) return;
        auto path=base+L"/"+rel;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!plainParents(path) || !GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info) ||
            info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT) ||
            info.nFileSizeHigh || !info.nFileSizeLow) {
            if (fromManifest) packed.emplace(name);
            return;
        }
        auto bytes=std::min<uint64_t>({remaining,2*ahead::MiB,info.nFileSizeLow});
        jobs.push_back({path,0,bytes});
        remaining-=bytes;
    }
    void list(const char* dir,const wchar_t* pattern) {
        std::string prefix(dir);
        auto path=base+L"/"+std::wstring(prefix.begin(),prefix.end());
        if (!plainParents(path)) return;
        WIN32_FIND_DATAW fd{};
        auto it=FindFirstFileW((path+L"/"+pattern).c_str(),&fd);
        if (it==INVALID_HANDLE_VALUE) return;
        struct Guard {HANDLE h; ~Guard(){FindClose(h);}} guard{it};
        unsigned count=0;
        do {
            std::string name=prefix;
            for (auto c:fd.cFileName) {
                if (!c) break;
                if (c>127) {name.clear();break;}
                name+=char(c>=L'A' && c<=L'Z'?c+32:c);
            }
            add(name);
        } while (++count<96 && FindNextFileW(it,&fd));
    }
    void load(const std::wstring& bin) {
        auto path=manifest(bin);
        if (!plain(path)) return;
        FILE* f=_wfopen(path.c_str(),L"rb");
        if (!f) return;
        struct Guard {FILE* f; ~Guard(){fclose(f);}} guard{f};
        char line[224];
        for (size_t i=0;i<limit && fgets(line,sizeof(line),f);++i) {
            auto n=strcspn(line,"\r\n");
            if (!line[n]) break;
            add(std::string_view(line,n),true);
        }
    }
};
}
