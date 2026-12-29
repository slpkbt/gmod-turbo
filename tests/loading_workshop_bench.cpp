// Synthetic compressed byte keys. No LZMA, game client or network traffic.
#include "workshop_turbo.cpp"
#include <chrono>
#include <cstdlib>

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

int main() {
    std::vector<uint8_t> data(16*1024*1024);
    uint32_t seed=937;
    for (auto& c:data) {
        seed=1664525u*seed+1013904223u;
        c=uint8_t(seed>>24);
    }
    uint64_t signature=0;
    constexpr unsigned rounds=6;
    for (unsigned i=0;i<=rounds;++i) {
        auto t=std::chrono::steady_clock::now();
        uint64_t sum=0;
        for (unsigned pos=0;pos<data.size();pos+=8192) {
            auto k=MakeSpecKey(data.data()+pos,8192);
            sum^=SpecUnpackKeyHash{}(k);
        }
        if (!i) signature=sum;
        else if (signature!=sum || !signature) std::abort();
        if (i) {
            const auto us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t).count();
            std::printf("spec_key_16MiB_%u,1,%.3f,%llu\n",i,us,(unsigned long long)signature);
        }
    }
}
