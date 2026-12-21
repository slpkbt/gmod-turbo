#include "../src/lua_stage.h"
#include "../src/archive_ahead.h"
#include <cassert>
#include <filesystem>
#include <fstream>

namespace fs=std::filesystem;
using namespace joinplan;
using namespace ahead;
static auto yes=[] {return true;};
static auto no=[] {return false;};

static void historyChecks(const std::wstring& path) {
    assert(key("Example.test:1234")==key("example.test:1234"));
    assert(!key("") && !key("invalid address"));
    Recorder state;
    FileId id{0xab,0x01};
    assert(filename(id)==L"ab01000000000000000000000000000000000000.lua");
    state.begin(1,false);
    state.workshop({22});
    state.finish();
    assert(!state.ready());
    state.begin(1,true);
    state.workshop({12,13});
    state.begin(2,true); // Discard unfinished attempts.
    state.workshop({45,46,47});
    state.workshop({46});
    state.scripts({id,id});
    state.finish();
    assert(state.ready() && state.flush(path) && !state.ready());
    auto p=read(path);
    assert(p.size()==1 && select(p,1).empty() && select(p,2).lua.size()==1);
    assert(select(p,0).addons==std::vector<uint64_t>({45,46,47}));
    for (uint64_t server=3;server<14;++server)
        p=update(std::move(p),Plan{server,{id},{server}});
    assert(p.size()==maxServers && select(p,0).server==13 && select(p,2).empty());
    assert(write(path,p) && read(path).size()==maxServers);
    for (auto length:{16,7,3}) {
        fs::resize_file(path,length);
        assert(read(path).empty());
    }
    p.front().addons.resize(maxGma+1);
    assert(!write(path,p));
    std::atomic<uint64_t> left{MiB},total{0};
    workers(4,[&]{ for(int n=0;n<128;++n) total+=reserveRead(left,21027); });
    assert(total==MiB && !left);
    const auto root=L"C:\\Games\\common\\GarrysMod";
    assert(!archivePath(root,45,"c:/games/workshop/content/4000/45/ok.gma").empty());
    assert(archivePath(root,45,"c:/games/workshop/content/4000/12/ok.gma").empty());
    assert(archivePath(root,45,"c:/games/workshop/content/4000/45/../bad.gma").empty());
    assert(archivePath(root,45,"c:/games/workshop/content/4000/45/file:bad.gma").empty());
    assert(archivePath(root,45,"//host/share/test.gma").empty());
    assert(archivePath(root,45,"c:/games/common/GarrysMod/garrysmod/cache/workshop/45.gma").size());
    Reader r;
    assert(!r.prefetch(path,0,4*MiB,no));
    assert(r.prefetch(path,0,4*MiB,yes)==3);
    assert(!mapPages(r,path,0,256,no));
    assert(!mapPages(r,path,15,MiB,yes));
    assert(!r.prefetch(L"does_not_exist.invalid",0,4*MiB,yes));
    std::vector<uint8_t> buf(1024);
    assert(!archiveHeader(path,buf).valid);
    puts("History round trip, limits, cancelled joins, corrupt data, short files and fallback passed");
}
static void checkMap(const fs::path& archive) {
    Reader reader;
    std::vector<uint8_t> buf(256*1024);
    auto info=archiveHeader(archive.wstring(),buf);
    assert(info.valid && info.mapBytes && info.mapOffset+info.mapBytes<=fs::file_size(archive));
    std::ifstream f(archive,std::ios::binary);
    f.seekg(info.mapOffset);
    char magic[4]{};
    f.read(magic,4);
    assert(!memcmp(magic,"VBSP",4));
    assert(mapPages(reader,archive.wstring(),info.mapOffset,info.mapBytes,yes)==info.mapBytes);
    auto raw=buf;
    for (size_t i=0;i<info.mapOffset;++i)
        assert(!prewarm::inspect(buf.data(),i,fs::file_size(archive),i).valid);
    raw[0]^=255;
    assert(!prewarm::inspect(raw.data(),raw.size(),fs::file_size(archive),raw.size()).valid);
    printf("Local map payload %llu bytes verified\n",info.mapBytes);
}
static void checkLua(const std::wstring& root,const std::wstring& file) {
    // Use a reproducible mixed-age sample of local files as a stand-in
    // for the previous session. The fixture never evaluates Lua.
    Plan plan{12};
    for (const auto& entry:fs::directory_iterator(fs::path(root)/"garrysmod/cache/lua")) {
        if (entry.path().extension()!=".lua" || entry.file_size()>=65536) continue;
        std::ifstream in(entry.path(),std::ios::binary);
        FileId id{};
        if (in.read(reinterpret_cast<char*>(id.data()),20) && filename(id)==entry.path().filename())
            plan.lua.push_back(id);
        if (plan.lua.size()==1525) break;
    }
    assert(plan.lua.size()>=16 && write(file,{plan}));
    auto hints=select(read(file),12);
    LuaAhead cache;
    assert(!prepareLua(root,hints,cache,cache.reset(),true,0,no).files);
    for (int repeat:{0,1,1,0,1,0}) {
        auto gen=cache.reset();
        auto r=prepareLua(root,repeat?hints:Plan{},cache,gen,true,0,yes);
        assert(r.threads && r.decoded && r.planned==(repeat?hints.lua.size():0));
        unsigned hits=0;
        for (auto id:plan.lua) {
            std::ifstream in(fs::path(root)/"garrysmod/cache/lua"/filename(id),std::ios::binary);
            uint8_t src[65536];
            in.read(reinterpret_cast<char*>(src),sizeof(src));
            size_t size=in.gcount();
            std::vector<uint8_t> ref;
            if (size<=45) continue;
            auto data=cache.findExact(src+32,size-32);
            if (!data) continue;
            assert(DecodeLzmaMemory(src+32,size-32,ref) && ref==*data);
            src[size-1]^=1;
            assert(!cache.findExact(src+32,size-32));
            ++hits;
        }
        if (repeat) assert(hits==r.decoded && r.files==plan.lua.size());
        printf("repeat=%d reads=%u staged=%u matches=%u elapsed=%.1f ms\n",repeat,r.files,r.decoded,hits,r.ms);
    }
}
static void checkBoot(const std::wstring& root) {
    auto jobs=bootPlan(root);
    assert(!jobs.empty());
    for (int mapped:{0,1,1,0,0,1}) {
        std::atomic<size_t> next{0};
        std::atomic<uint64_t> sum{0};
        LARGE_INTEGER freq{},start{},end{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        workers(6,[&] {
            Reader r;
            for (;;) {
                auto i=next++;
                if (i>=jobs.size()) return;
                auto& j=jobs[i];
                const auto n=mapped ? r.prefetch(j.path,j.offset,j.bytes,yes) : r.read(j.path,j.offset,j.bytes,yes);
                assert(n==j.bytes);
                sum+=n;
            }
        });
        QueryPerformanceCounter(&end);
        printf("boot mapped=%d bytes=%llu elapsed=%.2f ms\n",mapped,sum.load(),(end.QuadPart-start.QuadPart)*1000./freq.QuadPart);
    }
}
int main(int argc,char** argv) {
    const auto path=L"dist\\join-fixture-"+std::to_wstring(GetCurrentProcessId())+L".bin";
    historyChecks(path);
    if (argc>1) {
        auto root=fs::path(argv[1]).wstring();
        checkBoot(root);
        checkLua(root,path);
    }
    if (argc>2) checkMap(argv[2]);
}
