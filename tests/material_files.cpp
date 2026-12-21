#include "../src/filesystem_turbo.cpp"
#include <cassert>
#include <thread>
TurboConfig g_cfg;
TurboStats g_stats;
void TurboLog(const char*,...) {}
static bool joining=true, live=false, mounted=false;
bool FastJoin_IsInProgress() {return joining;}
bool EnginePatch_ClientActive() {return live;}
static bool available(void*,const char*,const char*) {return mounted;}
static long timestamp(void*,const char*,const char*) {return mounted ? 1234 : 0;}
static void* openFile(void*,const char*,const char*,unsigned,const char*,char**) {
    return mounted ? &mounted : nullptr;
}
static void lateMount() {
    g_cfg.enable_filesystem_cache=true;
    g_origFileExists=available;
    g_origGetFileTime=timestamp;
    g_origOpenEx=openFile;
    joining=false;
    for (auto id:{"GAME","MOD",static_cast<const char*>(nullptr)}) {
        for (auto path:{"models/test.mdl","Models/test.vvd","./models/test.dx90.vtx",
                        "Materials\\test.vtf","materials/test.vmt","particles/fx.pcf"}) {
            FileSystemTurbo_Invalidate();
            live=false;
            mounted=false;
            assert(!Hook_FileExists(nullptr,path,id)); // menu miss
            auto prev=g_stats.fs_neg_cache_hits.load();
            assert(!Hook_FileExists(nullptr,path,id));
            assert(g_stats.fs_neg_cache_hits==prev+1);
            live=true;
            assert(!Hook_FileExists(nullptr,path,id));
            assert(!Hook_OpenEx(nullptr,path,"rb",0,id,nullptr));
            assert(!Hook_GetFileTime(nullptr,path,id));
            mounted=true; // late mount without an AddSearchPath callback
            assert(Hook_FileExists(nullptr,path,id));
            assert(Hook_OpenEx(nullptr,path,"rb",0,id,nullptr)==&mounted);
            assert(Hook_GetFileTime(nullptr,path,id)==1234);
        }
    }
    joining=true;
    live=false;
    mounted=false;
    matfiles::Window w(true);
    auto path="materials/new.vmt";
    assert(!Hook_FileExists(nullptr,path,"GAME"));
    assert(!Hook_GetFileTime(nullptr,path,"GAME"));
    mounted=true;
    assert(Hook_FileExists(nullptr,path,"GAME"));
    assert(Hook_GetFileTime(nullptr,path,"GAME")==1234);
    puts("Late mount without invalidation and immediate retry passed");
}
static thread_local unsigned calls=0;
static bool exists(void*,const char*,const char*) {++calls; return true;}
static long timeOf(void*,const char*,const char*) {++calls; return 555;}
int main() {
    using namespace matfiles;
    g_origFileExists=exists;
    g_origGetFileTime=timeOf;
    const auto s="materials/test.vtf";
    assert(!Window::current && Hook_FileExists(nullptr,s,"GAME"));
    assert(Hook_FileExists(nullptr,s,"GAME") && calls==2);
    {
        Window w(true);
        auto lookup=[] {++calls;return 1L;};
        assert(w.get(Exists,s,"GAME",1,1,lookup)==1);
        assert(w.get(Exists,s,"GAME",1,2,lookup)==1 && calls==3);
        assert(w.get(Exists,s,"GAME",1,33,lookup)==1 && calls==4);
        assert(w.get(Time,s,"GAME",1,34,lookup)==1 && calls==5);
        assert(w.get(Time,s,nullptr,1,35,lookup)==1 && calls==6);
        assert(w.get(Time,s,nullptr,2,36,lookup)==1 && calls==7);
        assert(w.get(Time,s,"DATA",2,37,lookup)==1 && calls==8);
        for(auto name:{"materials/foo.txt","materials/../foo.vmt","data/a.vtf","models/b.mdl"}) {
            const auto old=calls;
            for(int i=0;i<3;++i) assert(w.get(Time,name,"GAME",1,1,lookup)==1);
            assert(calls==old+3);
        }
        { Window nested(false); assert(!Window::current); }
        assert(Window::current==&w);
        std::thread other([] { assert(!Window::current); });
        other.join();
        assert(Hook_FileExists(nullptr,s,"GAME"));
        FileSystemTurbo_Invalidate();
        const auto old=calls;
        assert(Hook_FileExists(nullptr,s,"GAME") && calls==old+1);
        assert(Hook_GetFileTime(nullptr,s,"GAME")==555 && calls==old+2);
        assert(w.hits==1);
    }
    assert(!Window::current);
    lateMount();
    puts("Material metadata scope, path IDs, nested calls, mounts, threads and TTL passed");
}
