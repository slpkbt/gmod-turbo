// Drive the production lookup and extraction callbacks with local compressed
// data and a fake Source output buffer. No engine code or Lua is executed.
#include "../src/workshop_turbo.cpp"
#include <cassert>
#include <filesystem>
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
static unsigned completions=0;
void FastJoin_OnWorkshopDone() {++completions;}
void FastJoin_TouchLuaActivity() {}
static unsigned misses=0;
static bool original(const uint8_t*,uint32_t,void*,uint32_t,uint64_t) {++misses; return false;}
static void* getFile(void* self,const char*) {return self;}
struct Buffer {
    void** vt;
    uint8_t* ptr;
    uint64_t capacity,pos,len;
};
static bool ensure(void* self,uint64_t n) {return static_cast<Buffer*>(self)->capacity>=n;}
static std::vector<std::vector<uint8_t>> inputs;
static int count(void*) {return int(inputs.size());}
static const void* dataAt(void*,int i,int* len) {
    *len=int(inputs[i].size());
    return inputs[i].data();
}
static unsigned mounts=0;
static bool mockMount(void*,const MsvcStringView* path,void*,uint64_t id,uint64_t,int) {
    assert(path->ToStdString()=="tests/join_extract.cpp");
    ++mounts;
    return id!=5;
}
static void* same(void* p) {return p;}
static void mountChecks() {
    void* slots[5]{};
    slots[4]=(void*)same;
    slots[2]=(void*)mockMount;
    void** table=slots;
    void* obj=&table;
    g_ppGarrysMod=&obj;
    g_workshopSubSlot=4;
    g_wsCacheLoaded=true;
    for (int i=1;i<=6;++i) g_wsCache[i]={"tests/join_extract.cpp",1};
    g_cfg.enable_postspawn_prewarm=false;
    struct Queue {
        uint64_t reserved[2]{};
        uint64_t** blocks;
        size_t count=4,begin=0,size=5;
        uint8_t tail[128]{};
    } q{};
    uint64_t data[]{1,2,3,4,5,6,0,0};
    uint64_t* blocks[]{data,data+2,data+4,data+6};
    q.blocks=blocks;
    assert(!TryInstantMountCachedAddons(&q,{1,2},{4},&obj));
    assert(TryInstantMountCachedAddons(&q,{1,2,3,4,5},
        {4,4|kEItemStateNeedsUpdate,0,4|kEItemStateDownloading,4},&obj));
    assert(q.size==4 && data[0]==2 && data[1]==3 && data[2]==4 && data[3]==5);
    assert(mounts==2 && !completions);
    q.size=2;
    data[0]=1; data[1]=6;
    assert(TryInstantMountCachedAddons(&q,{1,6},{4,4},&obj));
    assert(mounts==3 && q.size==0 && completions==1);
    g_ppGarrysMod=nullptr;
    puts("Mixed Workshop content, mount failure, duplicates and cached completion passed");
}
int main(int argc,char** argv) {
    mountChecks();
    assert(argc==2);
    using namespace std::filesystem;
    auto gen=g_luaAhead.reset();
    for (const auto& f:directory_iterator(path(argv[1])/"garrysmod/cache/lua")) {
        if (f.path().extension()!=".lua" || !f.is_regular_file() || f.file_size()>=65536) continue;
        std::ifstream file(f.path(),std::ios::binary);
        std::vector<uint8_t> bytes(f.file_size());
        if (file.read(reinterpret_cast<char*>(bytes.data()),bytes.size()) &&
            g_luaAhead.stage(gen,bytes.data(),bytes.size())) inputs.push_back(std::move(bytes));
        if (inputs.size()==1525) break;
    }
    assert(inputs.size()>16);
    g_origLzmaExtract=original;
    g_origDataPackGetFile=getFile;
    void* table[12]{};
    table[3]=(void*)count;
    table[11]=(void*)dataAt;
    void** vt=table;
    void* self[]={nullptr,&vt};
    joinplan::recorder.begin(29,true);
    assert(Hook_GModDataPack_GetFile(self,"fixture")==self);
    assert(g_hud.lua_spec_ready==inputs.size());
    assert(!g_specPoolStarted && g_specCache.empty() && g_specQueue.empty());
    joinplan::recorder.finish();
    auto dst=L"dist\\join-extract-"+std::to_wstring(GetCurrentProcessId())+L".bin";
    assert(joinplan::recorder.flush(dst));
    auto plan=joinplan::select(joinplan::read(dst),29);
    assert(plan.lua.size()==inputs.size());
    void* methods[]{nullptr,nullptr,(void*)ensure};
    for (auto& in:inputs) {
        auto* p=in.data()+32;
        const auto n=uint32_t(in.size()-32);
        std::vector<uint8_t> ref;
        assert(DecodeLzmaMemory(p,n,ref));
        std::vector<uint8_t> out(ref.size()+8,0xa1);
        Buffer buffer{methods,out.data(),out.size(),4,4};
        auto invoke=[&](size_t cap){return Hook_DataPackLzmaExtract(p,n,&buffer,0,cap);};
        p[n-1]^=1;
        assert(!invoke(ref.size()));
        p[n-1]^=1;
        buffer.capacity=3;
        assert(!invoke(0));
        buffer.capacity=out.size();
        if (ref.size()>1) assert(!invoke(ref.size()-1));
        assert(buffer.pos==4 && buffer.len==4 && invoke(ref.size()));
        assert(buffer.pos==ref.size()+4 && buffer.len==buffer.pos);
        assert(!memcmp(out.data()+4,ref.data(),ref.size()) && out[3]==0xa1 && out[buffer.pos]==0xa1);
    }
    assert(g_stats.lua_spec_unpacked==inputs.size() && misses>=2*inputs.size());
    WorkshopTurbo_OnDisconnect();
    assert(!g_luaAhead.used && g_specLastTbl==nullptr);
    printf("Production disk hit path %zu, fallbacks %u, no extra decompressors started\n",inputs.size(),misses);
}
