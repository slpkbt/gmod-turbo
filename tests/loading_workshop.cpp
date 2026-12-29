#undef NDEBUG
#include "../src/workshop_turbo.cpp"
#include <cassert>
#include <fstream>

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
static int rejected=0;
static bool fallback(const uint8_t*,uint32_t,void*,uint32_t,uint64_t) {++rejected; return false;}
struct Buffer {void** methods; uint8_t* dst; uint64_t cap,pos,len;};
static bool ensure(void* self,uint64_t n) {
    // Simulate engine re-entry. This callback must hold no lock.
    assert(TryAcquireSRWLockExclusive(&g_specCacheLock));
    ReleaseSRWLockExclusive(&g_specCacheLock);
    WorkshopTurbo_OnDisconnect();
    return n<=static_cast<Buffer*>(self)->cap;
}
int main(int argc,char** argv) {
    assert(argc==2);
    std::ifstream in(argv[1],std::ios::binary);
    in.seekg(32);
    std::vector<uint8_t> payload{std::istreambuf_iterator<char>(in),{}};
    std::vector<uint8_t> reference;
    assert(DecodeLzmaMemory(payload.data(),payload.size(),reference));
    const auto key=MakeSpecKey(payload.data(),payload.size());
    const auto gen=g_specGen.load();
    assert(!QueueSpecTask({key,gen-1,payload}));
    g_specQueuedBytes=kSpecQueueLimit;
    assert(!QueueSpecTask({key,gen,payload}));
    g_specQueuedBytes=0;
    assert(QueueSpecTask({key,gen,payload}));
    assert(!QueueSpecTask({key,gen,payload}));
    g_cfg.enable_fast_join=g_cfg.enable_parallel_lua_unpack=true;
    g_origLzmaExtract=fallback;
    std::vector<uint8_t> dst(reference.size(),0);
    void* methods[]{nullptr,nullptr,(void*)ensure};
    Buffer out{methods,dst.data(),dst.size(),0,0};
    auto invoke=[&]{return Hook_DataPackLzmaExtract(payload.data(),payload.size(),&out,0,dst.size());};
    auto wrong=payload;
    wrong.back()^=1;
    g_specCache[key]=std::make_shared<DecodedScript>(DecodedScript{reference,wrong});
    assert(!invoke() && rejected==1 && !out.pos);
    g_specCache.clear();
    EnsureSpecUnpackPool();
    g_specQueueCv.notify_all();
    const auto start=GetTickCount64();
    while (!g_hud.lua_spec_ready.load() && GetTickCount64()-start<3000) Sleep(1);
    assert(g_hud.lua_spec_ready.load()==1 && invoke());
    assert(dst==reference && out.pos==dst.size() && out.len==out.pos);
    assert(!g_specResidentBytes && !g_specQueuedBytes && !invoke() && rejected==2);
    WorkshopTurbo_Shutdown();
    puts("Speculative decode, full queue, stale generation, key collision, reentry and disconnect passed");
}
