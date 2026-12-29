// Offline queue regression test. No WinHTTP module is loaded.
#undef NDEBUG
#include "../src/workshop_turbo.cpp"
#include "../src/fastdl_turbo.cpp"
#include <cassert>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
TurboConfig g_cfg;
TurboStats g_stats;
WorkshopHudState g_hud;
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*,...) {}
void TurboConsoleMsg(const char*,...) {}
DWORD_PTR EnginePatch_GetBgMask() {return 0;}
void FastJoin_OnConnectStart(const char*) {}
bool FastJoin_IsInProgress() {return false;}
void FastJoin_OnWorkshopDone() {}
void FastJoin_TouchLuaActivity() {}
static std::atomic<unsigned> invalidations{0};
void FileSystemTurbo_Invalidate() {++invalidations;}

static std::vector<uint8_t> readBytes(const fs::path& path) {
    std::ifstream file(path,std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file),{}};
}
template<class Fn>
static void until(Fn predicate) {
    const auto start = GetTickCount64();
    while (!predicate()) {
        assert(GetTickCount64()-start<5000);
        Sleep(1);
    }
}
static bool stockWrite;
static void stock(void*,int,const uint8_t*,uint32_t,bool write) {stockWrite=write;}

static void testStopTransition() {
    // Pause while the consumer owns the wait mutex, just after checking
    // the predicate. The signal must wait for the transition into wait().
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stop{false}, checked{false}, stopping{false};
    std::vector<std::thread> workers;
    workers.emplace_back([&] {
        std::unique_lock lock(mutex);
        assert(!stop.load());
        checked=true;
        until([&]{return stopping.load();});
        Sleep(5);
        assert(!stop.load());
        assert(cv.wait_for(lock,std::chrono::seconds(2),[&]{return stop.load();}));
    });
    until([&]{return checked.load();});
    stopping=true;
    StopWorkshopPool(mutex,stop,cv,workers);
    assert(workers.empty());
}

static void testLua(const fs::path& root) {
    g_cfg.enable_fast_join=false;
    g_hud.in_world=true;
    g_origSetFileContents=stock;
    std::vector<uint8_t> bytes(2048,0xAB);
    auto submit=[&] {
        Hook_NetSetLuaFileContents(nullptr,1,bytes.data(),uint32_t(bytes.size()),true);
    };
    // A missing parent directory prevents offload.
    submit();
    assert(stockWrite && !g_luaCachePoolStarted.load());
    // Controlled admission with no running consumers.
    g_luaCachePoolStarted=true;
    g_luaWriteBytes=kLuaWriteLimit-bytes.size()+1;
    submit();
    assert(stockWrite && g_luaCacheQueue.empty());
    g_luaWriteBytes=0;
    for (size_t i=0;i<kLuaWriteCount;++i) g_luaCacheQueued.insert(std::to_wstring(i));
    submit();
    assert(stockWrite && g_luaCacheQueue.empty());
    g_luaCacheQueued.clear();
    submit();
    submit();
    assert(!stockWrite && g_luaCacheQueue.size()==1 && g_luaWriteBytes==bytes.size());
    const auto name=g_luaCacheQueue.front().hexName;
    assert(name==L"abababababababababababababababababababab.lua");
    // Fail the first attempt, then retry the same key on a healthy directory.
    auto idle=[] {std::lock_guard lock(g_luaCacheMtx);return g_luaCacheQueued.empty() && !g_luaWriteBytes;};
    g_luaCacheWorkers.emplace_back(LuaCacheWorkerLoop,0);
    until(idle);
    const auto dir=root/"garrysmod/cache/lua";
    assert(!fs::exists(dir/name));
    fs::create_directories(dir);
    submit();
    until(idle);
    assert(!stockWrite && readBytes(dir/name)==bytes && g_hud.lua_cache_written.load()==1);
    bytes.back()=1;
    submit();
    until(idle);
    assert(readBytes(dir/name).back()==0xAB && g_hud.lua_cache_written.load()==1);
    for (unsigned i=0;i<50;++i) {
        bytes[0]=uint8_t(i);
        submit();
        assert(!stockWrite);
    }
    EnsureSpecUnpackPool();
    EnsureExtractPoolStarted();
    WorkshopTurbo_Shutdown();
    WorkshopTurbo_Shutdown();
    assert(idle() && g_hud.lua_cache_written.load()==51);
    for (const auto& entry:fs::directory_iterator(dir)) assert(entry.path().extension()==".lua");
    submit();
    assert(stockWrite);
}

static fs::path download;
static std::atomic<unsigned> requests{0};
static std::atomic<bool> waitingForEof{false}, allowEof{false};
static bool QueueFastDL(const std::string& base, const char* path) {
    return QueueFastDL(base,path,g_dlGeneration.load());
}
static int phase=0;
static BOOL WINAPI fakeRead(void*,void* dst,DWORD,LPDWORD count) {
    if (!phase++) {
        assert(!fs::exists(download));
        *count=3;
        std::memcpy(dst,requests==4 ? "old" : "new",3);
        return TRUE;
    }
    phase=0;
    *count=0;
    if (requests==4) {
        waitingForEof=true;
        until([] {return allowEof.load();});
    }
    if (requests==2) std::ofstream(download,std::ios::binary)<<"winner";
    return requests==1 ? FALSE : TRUE;
}
static void testFastDL(const fs::path& root) {
    const std::string base="https://fixture.invalid";
    g_dlPoolStarted=true;
    assert(!QueueFastDL(std::string(2049,'x'),"a.vtf"));
    for (size_t i=0;i<kFastDLQueueLimit;++i) assert(QueueFastDL(base,std::to_string(i).c_str()));
    assert(!QueueFastDL(base,"over.vtf"));
    g_dlQueue.clear();
    g_dlSeen.clear();
    g_downloadRoot=(root/"garrysmod/download").native();
    // Use only test stubs. One consumer runs the real disk path.
    g_http.Open=[](LPCWSTR,DWORD,LPCWSTR,LPCWSTR,DWORD)->void*{return &g_http;};
    g_http.Connect=[](void* p,LPCWSTR,WORD,DWORD){return p;};
    g_http.OpenRequest=[](void* p,LPCWSTR,LPCWSTR path,LPCWSTR,LPCWSTR,LPCWSTR*,DWORD){
        ++requests;
        download=fs::path(g_downloadRoot)/(path+1);
        return p;
    };
    g_http.SendRequest=[](void*,LPCWSTR,DWORD,void*,DWORD,DWORD,DWORD_PTR)->BOOL{return TRUE;};
    g_http.ReceiveResponse=[](void*,void*)->BOOL{return TRUE;};
    g_http.QueryHeaders=[](void*,DWORD,LPCWSTR,void* out,LPDWORD,LPDWORD)->BOOL {
        *static_cast<DWORD*>(out)=200;return TRUE;
    };
    g_http.ReadData=fakeRead;
    g_http.CloseHandle=[](void*)->BOOL{return TRUE;};
    assert(QueueFastDL(base,"partial.vtf"));
    assert(!QueueFastDL(base,"partial.vtf"));
    assert(QueueFastDL(base,"race.vtf"));
    assert(QueueFastDL(base,"complete.vtf"));
    g_dlWorkers.emplace_back(FastDLWorkerLoop);
    until([]{return invalidations.load()==1;});
    const fs::path dir(g_downloadRoot);
    assert(!fs::exists(dir/"partial.vtf") && requests==3);
    auto bytes=readBytes(dir/"race.vtf");
    assert(std::string(bytes.begin(),bytes.end())=="winner");
    bytes=readBytes(dir/"complete.vtf");
    assert(std::string(bytes.begin(),bytes.end())=="new");
    const auto old=g_dlGeneration.load();
    assert(QueueFastDL(base,"repeat.vtf"));
    assert(QueueFastDL(base,"stale.vtf"));
    g_dlCv.notify_one();
    until([]{return waitingForEof.load();});
    // Reset must not wait for WinHTTP. Neither a delayed sweep nor the
    // pending EOF may publish work from the previous connection.
    // A zero-length manager queue must also cancel inside the sweep throttle,
    // even when the user left before the client Lua close callback existed.
    struct Manager { void* vt; const uint8_t* const* requests; uint64_t pad; int count; } manager{};
    static_assert(offsetof(Manager,count)==0x18);
    g_origDownloadMgrUpdate=[](void* self) { ++static_cast<Manager*>(self)->count; };
    g_cfg.enable_fast_join=true;
    g_cfg.enable_fastdl_parallel=true;
    g_lastDlSource=base;
    g_lastDlSweepTick=GetTickCount64();
    Hook_DownloadManager_Update(&manager);
    assert(manager.count==1 && g_lastDlSource.empty());
    assert(!QueueFastDL(base,"late.vtf",old));
    assert(QueueFastDL(base,"repeat.vtf"));
    assert(QueueFastDL(base,"partial.vtf"));
    allowEof=true;
    until([]{return invalidations.load()==3;});
    assert(!QueueFastDL(base,"repeat.vtf"));
    FastDLTurbo_Shutdown();
    FastDLTurbo_Shutdown();
    assert(!fs::exists(dir/"stale.vtf") && requests==6);
    for (auto name:{"repeat.vtf","partial.vtf"}) {
        bytes=readBytes(dir/name);
        assert(std::string(bytes.begin(),bytes.end())=="new");
    }
    for (const auto& entry:fs::directory_iterator(dir)) assert(entry.path().extension()==".vtf");
    assert(!QueueFastDL(base,"late.vtf"));
}

int main() {
    const auto root=fs::absolute(fs::path("dist/review")/("queues-"+std::to_string(GetCurrentProcessId())+
                               "-"+std::to_string(GetTickCount64())));
    assert(fs::create_directories(root/"bin/win64"));
    assert((root/"bin/win64").native().size()<MAX_PATH);
    wcscpy(g_moduleDir,(root/"bin/win64").c_str());
    testStopTransition();
    testLua(root);
    testFastDL(root);
    puts("Lua limits, fallback, duplicate, failed-write retry, drain, FastDL partial/race/success/reconnect and stop passed");
}
