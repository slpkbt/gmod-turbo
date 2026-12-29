#pragma once
#include "read_ahead.h"
#include <cstring>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace boot4 {
// Source VPK v1/v2 tree. Only inspect fixed base archives. Archive names
// always come from the plan, never from the on-disk directory or manifest.
struct Part { unsigned index; uint64_t start, end; };
inline bool parseTree(std::string_view tree,const std::unordered_set<std::string>& wanted,
                      std::vector<Part>& parts) {
    // VPK directories group by extension then folder. Index the small boot
    // manifest once, and validate but don't construct paths for unrelated files.
    using Names=std::unordered_set<std::string_view>;
    using Folders=std::unordered_map<std::string_view,Names>;
    std::unordered_map<std::string_view,Folders> byType;
    for (std::string_view path:wanted) {
        const auto slash=path.rfind('/'),dot=path.rfind('.');
        if (slash==path.npos || dot==path.npos || dot<=slash+1) continue;
        byType[path.substr(dot+1)][path.substr(0,slash)].insert(path.substr(slash+1,dot-slash-1));
    }
    auto token=[&](std::string_view& value) {
        auto n=tree.find('\0');
        if (n>240) return false;
        value=tree.substr(0,n);
        tree.remove_prefix(n+1);
        return true;
    };
    std::string_view ext,dir,name;
    while (token(ext)) {
        if (ext.empty()) return true;
        const auto folders=byType.find(ext);
        for (;;) {
            if (!token(dir)) return false;
            if (dir.empty()) break;
            const Names* names=nullptr;
            if (folders!=byType.end() && dir!=" ") {
                auto it=folders->second.find(dir);
                if (it!=folders->second.end()) names=&it->second;
            }
            for (;;) {
                if (!token(name)) return false;
                if (name.empty()) break;
                if (tree.size()<18) return false;
                auto u16=[&](size_t i){uint16_t v; memcpy(&v,tree.data()+i,2); return v;};
                auto u32=[&](size_t i){uint32_t v; memcpy(&v,tree.data()+i,4); return v;};
                const unsigned skip=18u+u16(4),index=u16(6);
                uint64_t at=u32(8),bytes=u32(12);
                if (u16(16)!=0xffff || tree.size()<skip) return false;
                tree.remove_prefix(skip);
                if (names && bytes && index<=999 && parts.size()<512 && names->contains(name))
                    parts.push_back({index,at,at+std::min(bytes,ahead::MiB)});
            }
        }
    }
    return false;
}
inline size_t archiveJobs(const std::wstring& prefix,const std::unordered_set<std::string>& wanted,
                          std::vector<ahead::Span>& jobs,uint64_t& budget) {
    if (wanted.empty() || !budget) return 0;
    auto dir=prefix+L"_dir.vpk";
    auto attr=GetFileAttributesW(dir.c_str());
    if (attr==INVALID_FILE_ATTRIBUTES || attr&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) return 0;
    auto f=_wfopen(dir.c_str(),L"rb");
    if (!f) return 0;
    struct Close {FILE* f; ~Close(){fclose(f);}} close{f};
    uint32_t header[3]{};
    if (fread(header,4,3,f)!=3 || header[0]!=0x55aa1234 || (header[1]!=1 && header[1]!=2) ||
        !header[2] || header[2]>4*ahead::MiB || (header[1]==2 && fseek(f,16,SEEK_CUR))) return 0;
    std::string tree(header[2],'\0');
    if (fread(tree.data(),1,tree.size(),f)!=tree.size()) return 0;
    std::vector<Part> parts;
    if (!parseTree(tree,wanted,parts)) return 0;
    std::sort(parts.begin(),parts.end(),[](const Part& a,const Part& b){
        return a.index!=b.index ? a.index<b.index : a.start<b.start;
    });
    for (size_t i=0;i<parts.size() && budget;) {
        auto p=parts[i++];
        while (i<parts.size() && parts[i].index==p.index && parts[i].start<=p.end+32768 &&
               parts[i].end<=p.start+2*ahead::MiB) {
            p.end=std::max(p.end,parts[i++].end);
        }
        wchar_t suffix[16]{};
        swprintf(suffix,16,L"_%03u.vpk",p.index);
        const auto path=prefix+suffix;
        auto a=GetFileAttributesW(path.c_str());
        if (a==INVALID_FILE_ATTRIBUTES || a&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) continue;
        const auto bytes=std::min(budget,p.end-p.start);
        jobs.push_back({path,p.start,bytes});
        budget-=bytes;
    }
    return parts.size();
}
}
