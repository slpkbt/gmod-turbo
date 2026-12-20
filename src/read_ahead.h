#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace ahead {
constexpr uint64_t MiB = 1024ULL * 1024;
constexpr DWORD chunk = 256 * 1024;

// Read-only page warming. Never expose a handle or a byte to Source. Each
// worker reuses one buffer across files. A cancelled job stops between reads.
class Reader {
    std::unique_ptr<unsigned char[]> buffer{new (std::nothrow) unsigned char[chunk]};
public:
    // Windows can populate file-backed pages without copying the entire
    // file through a user buffer. Never touch mapped data in this process.
    // Return bytes requested, not a claim about physical cache residency.
    template<class Active>
    uint64_t prefetch(const std::wstring& path,uint64_t offset,uint64_t bytes,Active active) {
        struct Range {void* address; SIZE_T length;};
        using Prefetch=BOOL(WINAPI*)(HANDLE,ULONG_PTR,Range*,ULONG);
        static const auto request=reinterpret_cast<Prefetch>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"PrefetchVirtualMemory"));
        if (!request || bytes<MiB || bytes>8*MiB || (offset&65535))
            return read(path,offset,bytes,active);
        if (!active()) return 0;
        HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) return 0;
        LARGE_INTEGER size{};
        bool ok=false;
        if (GetFileSizeEx(file,&size) && size.QuadPart>0 && uint64_t(size.QuadPart)>offset) {
            bytes=std::min(bytes,uint64_t(size.QuadPart)-offset);
            auto map=CreateFileMappingW(file,nullptr,PAGE_READONLY,0,0,nullptr);
            if (map) {
                auto ptr=MapViewOfFile(map,FILE_MAP_READ,DWORD(offset>>32),DWORD(offset),SIZE_T(bytes));
                if (ptr) {
                    Range r{ptr,SIZE_T(bytes)};
                    ok=active() && request(GetCurrentProcess(),1,&r,0);
                    UnmapViewOfFile(ptr);
                }
                CloseHandle(map);
            }
        }
        CloseHandle(file);
        return ok ? bytes : read(path,offset,bytes,active);
    }
    template<class Active>
    uint64_t read(const std::wstring& path, uint64_t offset, uint64_t bytes, Active active) {
        if (!buffer || !bytes || !active()) return 0;
        HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) return 0;
        LARGE_INTEGER start{};
        start.QuadPart=offset;
        uint64_t done=0;
        if (!offset || SetFilePointerEx(file,start,nullptr,FILE_BEGIN)) {
            while (done<bytes && active()) {
                DWORD got=0;
                DWORD want=static_cast<DWORD>(std::min<uint64_t>(chunk,bytes-done));
                if (!ReadFile(file,buffer.get(),want,&got,nullptr) || !got) break;
                done+=got;
            }
        }
        CloseHandle(file);
        return done;
    }
};

struct Span { std::wstring path; uint64_t offset, bytes; };
inline std::vector<Span> bootPlan(const std::wstring& root) {
    const auto bin=root+L"\\bin\\win64\\";
    const auto game=root+L"\\garrysmod\\bin\\win64\\";
    std::vector<Span> jobs;
    auto add=[&](const std::wstring& path) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info) ||
            info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return;
        const uint64_t size=(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
        for (uint64_t at=0;at<size && at<256*MiB;at+=8*MiB)
            jobs.push_back({path,at,std::min<uint64_t>(8*MiB,size-at)});
    };
    for (auto name:{L"menusystem.dll",L"lua_shared.dll",L"resources.dll",L"client.dll",L"server.dll"})
        add(game+name);
    for (auto name:{L"libcef.dll",L"v8_context_snapshot.bin",L"snapshot_blob.bin",L"icudtl.dat",
        L"html_chromium.dll",L"engine.dll",L"materialsystem.dll",L"shaderapidx9.dll",L"studiorender.dll",
        L"filesystem_stdio.dll",L"datacache.dll",L"vphysics.dll",L"stdshader_dx9.dll",L"GameUI.dll",
        L"vguimatsurface.dll",L"vgui2.dll",L"d3dcompiler_47.dll",L"chrome_elf.dll"}) add(bin+name);
    for (auto name:{L"garrysmod_dir.vpk",L"fallbacks_dir.vpk",L"scripts\\game_sounds_manifest.txt"})
        add(root+L"\\garrysmod\\"+name);
    for (auto name:{L"hl2_misc_dir.vpk",L"hl2_textures_dir.vpk",L"hl2_sound_misc_dir.vpk",
        L"content_hl2_dir.vpk",L"content_cstrike_dir.vpk"}) add(root+L"\\sourceengine\\"+name);
    for (auto name:{L"lua\\menu\\menu.lua",L"lua\\menu\\mainmenu.lua",L"lua\\menu\\loading.lua",
        L"lua\\includes\\init.lua",L"html\\menu.html",L"html\\loading.html",
        L"html\\js\\lua.js",L"html\\js\\ngLocalize.js",L"resource\\clientscheme.res",
        L"resource\\sourcescheme.res",L"gameinfo.txt"})
        add(root+L"\\garrysmod\\"+name);
    // Make headers available first. Spread the large CEF tail across workers.
    std::stable_sort(jobs.begin(),jobs.end(),[](const Span& a,const Span& b){return a.offset<b.offset;});
    return jobs;
}

template<class Task>
unsigned workers(unsigned count, Task task) {
    std::vector<std::thread> threads;
    try {
        for (unsigned i=1;i<count;++i) threads.emplace_back(task);
    } catch (...) {} // the coordinator drains the remaining queue
    task();
    for (auto& t:threads) t.join();
    return unsigned(threads.size())+1;
}

// Pair recently rebuilt model archives with their local Workshop inputs.
// Only warm pages, never mount a file or assume it is current or trusted.
inline bool wardrobeName(std::wstring_view name) {
    if (name.size()<9 || name.size()>16 || !name.ends_with(L".dat")) return false;
    auto id=name.substr(0,name.size()-4);
    return id.front()!=L'0' && id.find_first_not_of(L"0123456789")==id.npos;
}
// Retain headroom for map creation. Under memory pressure, only read
// recent rebuilt data files, never the second copy from Workshop.
inline uint64_t wardrobeBudget(uint64_t available) {
    if (available<2048*MiB) return 0;
    return available<4096*MiB ? 32*MiB : 192*MiB;
}
template<class Active>
uint64_t warmWardrobe(Reader& reader,const std::wstring& root,Active active,uint64_t cap=192*MiB) {
    if (!cap) return 0;
    const auto dir=root+L"\\garrysmod\\data\\shkola\\wardrobe";
    auto plain=[](const std::wstring& p){
        auto a=GetFileAttributesW(p.c_str());
        return a!=INVALID_FILE_ATTRIBUTES && !(a&FILE_ATTRIBUTE_REPARSE_POINT);
    };
    if (!active() || !plain(dir)) return 0;
    struct Item { std::wstring name; uint64_t time; };
    std::vector<Item> files;
    WIN32_FIND_DATAW fd{};
    HANDLE h=FindFirstFileW((dir+L"\\*.dat").c_str(),&fd);
    if (h==INVALID_HANDLE_VALUE) return 0;
    struct Guard {HANDLE h; ~Guard(){FindClose(h);}} guard{h};
    do {
        if (!active() || files.size()>=4096) break;
        if (!wardrobeName(fd.cFileName) || fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT) ||
            fd.nFileSizeHigh || fd.nFileSizeLow>30*MiB) continue;
        auto t=fd.ftLastWriteTime;
        files.push_back({fd.cFileName,(uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime});
    } while (FindNextFileW(h,&fd));
    std::sort(files.begin(),files.end(),[](auto& a,auto& b){return a.time>b.time;});
    auto steam=root;
    for(int i=0;i<2;i++) {
        auto j=steam.find_last_of(L"\\/");
        if(j==steam.npos) return 0;
        steam.resize(j);
    }
    uint64_t bytes=0;
    for(size_t i=0;i<files.size() && i<16 && bytes<cap && active();i++) {
        auto& name=files[i].name;
        bytes+=reader.read(dir+L"\\"+name,0,std::min<uint64_t>(cap-bytes,30*MiB),active);
        if (bytes>=cap || !active()) break;
        if (cap<=32*MiB) continue;
        auto folder=steam+L"\\workshop\\content\\4000\\"+name.substr(0,name.size()-4);
        if (plain(folder)) {
            HANDLE src=FindFirstFileW((folder+L"\\*.gma").c_str(),&fd);
            if (src!=INVALID_HANDLE_VALUE) {
                Guard source{src};
                if (!(fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) &&
                    !fd.nFileSizeHigh && fd.nFileSizeLow<=30*MiB)
                    bytes+=reader.read(folder+L"\\"+fd.cFileName,0,std::min<uint64_t>(cap-bytes,fd.nFileSizeLow),active);
            }
        }
    }
    return bytes;
}

struct Directory { const wchar_t* path; uint64_t bytes; unsigned files; };
inline constexpr Directory localAssets[]={
    {L"\\garrysmod\\download\\models",64*MiB,1500},
    {L"\\garrysmod\\download\\materials",64*MiB,1500},
    {L"\\garrysmod\\download\\sound",64*MiB,1500},
    {L"\\garrysmod\\materials\\spawnicons",64*MiB,3000},
    {L"\\garrysmod\\settings\\spawnlist",16*MiB,500}
};
template<class Active>
void warmDirectory(Reader& reader,const std::wstring& dir,Directory& remaining,Active active,unsigned depth=0) {
    if (!active() || depth>4 || !remaining.files || !remaining.bytes) return;
    auto attr=GetFileAttributesW(dir.c_str());
    if (attr==INVALID_FILE_ATTRIBUTES || (attr&FILE_ATTRIBUTE_REPARSE_POINT)) return;
    WIN32_FIND_DATAW fd{};
    HANDLE it=FindFirstFileExW((dir+L"\\*").c_str(),FindExInfoBasic,&fd,FindExSearchNameMatch,
                               nullptr,FIND_FIRST_EX_LARGE_FETCH);
    if (it==INVALID_HANDLE_VALUE) return;
    struct Guard { HANDLE it; ~Guard(){FindClose(it);} } guard{it};
    do {
        if (!active()) break;
        if (fd.cFileName[0]==L'.' || fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) continue;
        const auto path=dir+L"\\"+fd.cFileName;
        if (fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            warmDirectory(reader,path,remaining,active,depth+1);
        } else {
            const uint64_t size=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
            if (!size || size>16*MiB) continue;
            remaining.bytes-=reader.read(path,0,std::min(size,remaining.bytes),active);
            --remaining.files;
        }
    } while (remaining.bytes && remaining.files && FindNextFileW(it,&fd));
}

// Reserve the first ticket for the wardrobe. Directory enumeration can
// consume the entire join window before a worker asks for a second job.
template<class Active, class Wardrobe, class Folder>
void localQueue(std::atomic<unsigned>& next,Active active,Wardrobe wardrobe,Folder folder) {
    while (active()) {
        const unsigned ticket=next.fetch_add(1,std::memory_order_relaxed);
        if (!ticket) wardrobe();
        else if (ticket<=std::size(localAssets)) folder(ticket-1);
        else return;
    }
}
}
