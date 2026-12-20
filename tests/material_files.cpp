#include "../src/filesystem_turbo.cpp"
#include <cassert>
#include <thread>
TurboConfig g_cfg;
TurboStats g_stats;
void TurboLog(const char*,...) {}
bool FastJoin_IsInProgress() {return true;}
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
    puts("Material metadata scope, path IDs, nested calls, mounts, threads and TTL passed");
}
