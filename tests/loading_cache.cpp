// Drive the VFS hooks locally with callbacks that change mount state.
#undef NDEBUG
#include "../src/filesystem_turbo.cpp"
#include "../src/fastdl_turbo.cpp"
#include <cassert>
#include <filesystem>

TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*,...) {}
bool EnginePatch_ClientActive() {return false;}
bool FastJoin_IsInProgress() {return false;}

static bool mounted=false, change=false;
static unsigned calls=0;
static const char* key="scripts/thumbnail.png";
static bool available() {
    ++calls;
    if (change) {
        change=false;
        mounted=true;
        FileSystemTurbo_Invalidate();
        return false;
    }
    return mounted;
}
static bool exists(void*,const char*,const char*) {return available();}
static long stamp(void*,const char*,const char*) {return available()?987:0;}
static void* open(void*,const char*,const char* mode,unsigned,const char*,char**) {
    if (*mode=='w') {
        assert(!Hook_FileExists(nullptr,key,"GAME"));
        mounted=true;
        return &mounted;
    }
    return available()?&mounted:nullptr;
}
static void testEpoch() {
    auto probe=[&](auto query) {
        FileSystemTurbo_Invalidate();
        mounted=false;
        change=true;
        assert(!query());
        assert(query()); // a change during a miss must invalidate this miss, too
    };
    probe([]{return Hook_FileExists(nullptr,key,"GAME");});
    probe([]{return Hook_GetFileTime(nullptr,key,"GAME");});
    probe([]{return Hook_OpenEx(nullptr,key,"rb",0,"GAME",nullptr);});
    mounted=false;
    assert(Hook_OpenEx(nullptr,key,"wb",0,"GAME",nullptr));
    assert(Hook_FileExists(nullptr,key,"GAME"));
}
static void testIndependentQueries() {
    FileSystemTurbo_Invalidate();
    mounted=false;
    assert(!Hook_GetFileTime(nullptr,key,"GAME"));
    mounted=true;
    assert(Hook_FileExists(nullptr,key,"GAME"));
    assert(Hook_OpenEx(nullptr,key,"rb",0,"GAME",nullptr));
    for (const auto& path:{"//GAME/scripts/thumbnail.png","/scripts/thumbnail.png",
        "scripts/../x.vtf","scripts/name?.png","scripts/download.json","data/mod.vmt"}) {
        const auto old=calls;
        mounted=false;
        assert(!Hook_FileExists(nullptr,path,"GAME"));
        mounted=true;
        assert(Hook_FileExists(nullptr,path,"GAME") && calls==old+2);
    }
}
static void testContention() {
    Probe a{},b{};
    assert(makeProbe("scripts/one.png","GAME",Query::Exists,a));
    assert(makeProbe("scripts/two.png","GAME",Query::Exists,b));
    b.index=a.index; // deterministic direct-map collision
    NegCacheStore(a,10);
    assert(NegCacheLookup(a,10) && !NegCacheLookup(a,10+kNegCacheTtlMs));
    assert(!NegCacheLookup(b,10));
    auto& slot=g_negCache[a.index];
    assert(!slot.busy.test_and_set());
    NegCacheStore(b,10);
    assert(!NegCacheLookup(a,10));
    slot.busy.clear();
    assert(NegCacheLookup(a,10));
    std::atomic<unsigned> ready{0};
    ahead::workers(6,[&]{
        const auto id=ready++;
        for (int i=0;i<10000;++i) {
            if (!(id%2)) NegCacheStore(a,10);
            assert(!NegCacheLookup(b,10));
        }
    });
    FileSystemTurbo_Invalidate();
    assert(!NegCacheLookup(a,10));
}
static void testBootRecords() {
    using namespace boot4;
    recording=true;
    for (unsigned i=0;i<limit*2;++i) note(("RESOURCE\\Icons\\Img"+std::to_string(i)+".PNG").c_str());
    finish();
    assert(order.size()==limit && order.front()=="resource/icons/img0.png");
    const auto base=std::filesystem::absolute("dist/loading/records").wstring();
    std::filesystem::create_directories(base);
    assert(save(base)==limit);
    recording=true;
    note("scripts/restart.txt");
    finish();
    assert(order.size()==1 && order.front()=="scripts/restart.txt");
}
static void testParents() {
    namespace fs=std::filesystem;
    const auto p=fs::absolute("dist/loading/dirs")/std::to_string(GetCurrentProcessId())/
                 "materials"/"custom"/"nested";
    EnsureParentDirsW((p/"dummy.vmt").wstring());
    assert(fs::is_directory(p) && !fs::exists(p/"dummy.vmt"));
    EnsureParentDirsW((p/"dummy.vmt").wstring());
    assert(fs::is_directory(p));
}
int main() {
    g_origFileExists=exists;
    g_origGetFileTime=stamp;
    g_origOpenEx=open;
    testBootRecords();
    testParents();
    testEpoch();
    testIndependentQueries();
    testContention();
    puts("VFS epoch, independent calls, boot saturation, new and existing FastDL folders passed");
}
