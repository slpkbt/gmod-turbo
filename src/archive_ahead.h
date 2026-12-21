#pragma once
#include "prewarm_plan.h"
#include "read_ahead.h"

namespace ahead {
inline std::wstring archivePath(const std::wstring& root,uint64_t id,const std::string& utf8) {
    if (root.size()<4 || !id || utf8.empty() || utf8.size()>1024 || utf8.find('\0')!=utf8.npos) return {};
    std::wstring path(utf8.size(),0);
    auto len=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,utf8.data(),int(utf8.size()),path.data(),int(path.size()));
    if (!len) return {};
    path.resize(len);
    std::replace(path.begin(),path.end(),L'/',L'\\');
    auto steam=root;
    for (int i=0;i<2;++i) {
        auto pos=steam.find_last_of(L"\\/");
        if (pos==steam.npos) return {};
        steam.resize(pos);
    }
    const auto name=std::to_wstring(id);
    const auto cache=root+L"\\garrysmod\\cache\\workshop\\"+name+L".gma";
    if (!_wcsicmp(path.c_str(),cache.c_str())) return cache;
    const auto dir=steam+L"\\workshop\\content\\4000\\"+name+L"\\";
    if (path.size()<=dir.size()+4 || _wcsnicmp(path.c_str(),dir.c_str(),dir.size())) return {};
    const auto leaf=path.substr(dir.size());
    if (leaf.find_first_of(L"\\:*?")!=leaf.npos || leaf.front()==L'.' ||
        _wcsicmp(leaf.c_str()+leaf.size()-4,L".gma")) return {};
    return path;
}

inline prewarm::Priority archiveHeader(const std::wstring& path,std::vector<uint8_t>& buf,uint64_t* bytes=nullptr,uint64_t stride=0) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (buf.empty() || !GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info) ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    auto size=(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                            nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return {};
    DWORD got=0;
    const bool ok=ReadFile(file,buf.data(),DWORD(buf.size()),&got,nullptr)!=0;
    CloseHandle(file);
    if (!ok || !got) return {};
    if (bytes) *bytes=size;
    return prewarm::inspect(buf.data(),got,size,stride ? std::min(size,stride) : got);
}
inline uint64_t reserveRead(std::atomic<uint64_t>& budget,uint64_t size) {
    auto free=budget.load();
    while (free) {
        auto take=std::min(size,free);
        if (budget.compare_exchange_weak(free,free-take)) return take;
    }
    return 0;
}

template<class Active>
uint64_t mapPages(Reader& reader,const std::wstring& path,uint64_t offset,uint64_t bytes,Active active) {
    uint64_t done=0;
    while (done<bytes && active()) {
        const auto pos=offset+done;
        const auto block=std::min<uint64_t>(bytes-done,8*MiB-(pos&65535));
        const auto n=reader.prefetch(path,pos,block,active);
        done+=n;
        if (n<block) break;
    }
    return done;
}
}
