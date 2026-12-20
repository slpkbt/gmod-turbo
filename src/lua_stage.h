#pragma once
#include "join_history.h"
#include "lua_ahead.h"
#include "read_ahead.h"

namespace joinplan {
struct Preparation {
    size_t planned=0;
    unsigned files=0,decoded=0,threads=0;
    double ms=0;
};
template<class Active>
Preparation prepareLua(const std::wstring& root,const Plan& hint,LuaAhead& cache,uint64_t epoch,
                       bool decode,DWORD_PTR mask,Active active) {
    if (!active()) return {};
    LARGE_INTEGER freq{},start{},end{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    const auto dir=root+L"\\garrysmod\\cache\\lua\\";
    struct Entry { std::wstring name; uint64_t mtime; };
    std::vector<Entry> files;
    const auto planned=hint.lua.size()>=16 ? hint.lua.size() : 0;
    if (planned) {
        files.reserve(planned);
        for (const auto& id:hint.lua) files.push_back({filename(id),0});
    } else {
        WIN32_FIND_DATAW fd{};
        HANDLE find=FindFirstFileExW((dir+L"*.lua").c_str(),FindExInfoBasic,&fd,
                                     FindExSearchNameMatch,nullptr,FIND_FIRST_EX_LARGE_FETCH);
        if (find==INVALID_HANDLE_VALUE) return {};
        struct Guard { HANDLE f; ~Guard(){FindClose(f);} } guard{find};
        do {
            if (!active()) return {};
            if (fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const auto mt=(uint64_t(fd.ftLastWriteTime.dwHighDateTime)<<32)|fd.ftLastWriteTime.dwLowDateTime;
            files.push_back({fd.cFileName,mt});
        } while (FindNextFileW(find,&fd));
        const auto n=std::min<size_t>(5000,files.size());
        std::partial_sort(files.begin(),files.begin()+n,files.end(),
                          [](const auto& a,const auto& b){return a.mtime>b.mtime;});
        files.resize(n);
    }
    if (files.empty() || !active()) return {};
    std::atomic<size_t> next{0};
    std::atomic<unsigned> warmed{0},decoded{0};
    auto threads=ahead::workers(files.size()<=512 ? 3u : 6u,[&] {
        if (mask) SetThreadAffinityMask(GetCurrentThread(),mask);
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        uint8_t buf[65536];
        try {
            std::wstring full=dir;
            while (active()) {
                const auto i=next.fetch_add(1,std::memory_order_relaxed);
                if (i>=files.size()) break;
                full.resize(dir.size());
                full+=files[i].name;
                HANDLE h=CreateFileW(full.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                                     nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
                if (h==INVALID_HANDLE_VALUE) continue;
                DWORD rd=0;
                const bool ok=ReadFile(h,buf,sizeof(buf),&rd,nullptr) && rd;
                CloseHandle(h);
                if (!ok) continue;
                ++warmed;
                if (decode && rd<sizeof(buf) && active() && cache.stage(epoch,buf,rd)) ++decoded;
            }
        } catch (...) {}
    });
    QueryPerformanceCounter(&end);
    return {planned,warmed.load(),decoded.load(),threads,double(end.QuadPart-start.QuadPart)*1000/freq.QuadPart};
}
}
