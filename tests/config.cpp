#include "../src/config.cpp"
#include <cassert>
#include <filesystem>
#include <thread>

wchar_t g_moduleDir[MAX_PATH];
void TurboLog(const char*,...) {}
static int applied=0;
void EnginePatch_RequestApplyCVars() { ++applied; }
int main(int argc,char** argv) {
    namespace fs=std::filesystem;
    assert(argc==2);
    auto dir=fs::absolute(argv[1]);
    assert(fs::create_directories(dir));
    assert(dir.native().size()<MAX_PATH);
    wcscpy(g_moduleDir,dir.c_str());
    assert(commitFile(path(),"\xef\xbb\xbf[General]\nPreset=MaxFPS\n[Extra]\nKey=Один\n[Engine]\nFpsMax=240 ; keep\n"
                             "[DeepTurbo]\nEnableHudRtCache=1\n[Interface]\nVolume=500\n"));
    assert(TurboReloadConfig());
    assert(g_cfg.preset==TurboPreset::MaxFPS && g_cfg.fps_max==240 && g_cfg.ui_volume==100);
    assert(TurboSelectPreset(TurboPreset::Quality));
    assert(!g_cfg.enable_hud_rt_cache && !g_cfg.enable_smart_shadows && !g_cfg.skip_skybox_lua_pass);
    assert(!g_cfg.enable_skip_startup_workshop && !g_cfg.skip_remote_loadingurl && !g_cfg.enable_bone_cache);
    assert(fs::exists(path()+L".before-v7"));
    Document d;
    assert(d.read(path())==Read::Ok && d.entries.at("extra.key")=="Один");
    assert(d.encode(g_cfg).find("FpsMax=240 ; keep")!=std::string::npos);
    Config c=g_cfg;
    c.preset=TurboPreset::Custom;
    c.ui_volume=13; c.ui_russian=true; c.enable_bone_cache=true;
    c.use_dxvk=!c.use_dxvk;
    assert(TurboApplyConfig(c) && TurboRestartPending());
    assert(TurboExportConfig());
    assert(TurboResetConfig() && g_cfg.preset==TurboPreset::Quality);
    assert(TurboImportConfig());
    for (auto& f:fields) assert(f.get(c)==f.get(g_cfg));
    assert(g_cfg.preset==TurboPreset::Custom && g_cfg.ui_volume==13);
    auto handle=CreateFileW(path().c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    assert(handle!=INVALID_HANDLE_VALUE);
    int before=applied;
    assert(!TurboResetConfig() && applied==before && g_cfg.ui_volume==13);
    CloseHandle(handle);
    for (auto bad: {"[General]\nPreset=???","[Interface]\nVolume=1.5","[Engine]\nFpsMax=9999999999999","[General]\nSchema=9\nPreset=Quality","[test]\na=b","[Render]\nUseDXVK=-1"}) {
        assert(commitFile(path(true),bad));
        assert(!TurboImportConfig() && applied==before && g_cfg.ui_volume==13);
    }
    assert(commitFile(path(true),"[Engine]\nAggressiveDarkRPVisuals=1\n[Interface]\nRussian=False"));
    assert(TurboImportConfig() && !g_cfg.ui_russian && g_cfg.preset==TurboPreset::MaxFPS);
    std::atomic<bool> stop{false};
    std::thread readers[5];
    for (auto& t:readers) t=std::thread([&] {
        while (!stop.load()) {
            const auto copy=g_cfg;
            if (copy.preset==TurboPreset::Quality)
                assert(!copy.enable_smart_shadows && !copy.enable_bone_cache && !copy.enable_skip_startup_workshop);
            else assert(copy.preset==TurboPreset::MaxFPS && copy.enable_bone_cache);
        }
    });
    for(int i=0;i<32;i++) assert(TurboSelectPreset(i%2 ? TurboPreset::Quality : TurboPreset::MaxFPS));
    stop=true;
    for(auto& t:readers) t.join();
    Config external=g_cfg;
    external.fps_max=333;
    assert(commitFile(path(),Document{}.encode(external)));
    auto stale=g_cfg;
    stale.ui_russian=!stale.ui_russian;
    assert(!TurboApplyConfig(stale));
    assert(TurboReloadConfig() && g_cfg.fps_max==333);
    assert(commitFile(path(),"[Interface]\nVolume=oops"));
    assert(!TurboReloadConfig() && g_cfg.preset==TurboPreset::Quality);
    printf("PASS %zu settings, legacy + unknown fields, import/export, locked destination, five readers\n",std::size(fields));
}
