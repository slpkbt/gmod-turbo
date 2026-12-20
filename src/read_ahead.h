#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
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
}
