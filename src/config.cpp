#include "config.h"
#include "frame_profile.h"
#include <algorithm>
#include <charconv>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

const char* TurboPresetName(TurboPreset p) {
    switch (p) {
        case TurboPreset::Balanced: return "Balanced";
        case TurboPreset::MaxFPS: return "Performance";
        case TurboPreset::Custom: return "Custom";
        case TurboPreset::Extreme: return "Extreme";
        default: return "Quality";
    }
}

namespace {
using Config = TurboConfig;
enum Policy { Live, Install, Boot };
struct Field {
    const char *section, *key;
    Policy policy;
    bool Config::*toggle;
    int Config::*number;
    int low, high;
    int get(const Config& cfg) const { return toggle ? cfg.*toggle : cfg.*number; }
    void set(Config& cfg, int value) const {
        if (toggle) cfg.*toggle = value != 0;
        else cfg.*number = std::clamp(value, low, high);
    }
};
constexpr Field fields[] = {
#define BOOL_FIELD(section,key,id,policy) {#section,#key,policy,&Config::id,nullptr,0,1},
#define INT_FIELD(section,key,id,policy,lo,hi) {#section,#key,policy,nullptr,&Config::id,lo,hi},
#include "settings.def"
#undef INT_FIELD
#undef BOOL_FIELD
};
void normalize(Config& cfg) {
    for (auto& f : fields) f.set(cfg,f.get(cfg));
    if (cfg.preset == TurboPreset::Quality) {
        cfg.enable_bone_cache = cfg.enable_smart_shadows = cfg.enable_hiz_occlusion = false;
        cfg.enable_staticprop_cull = cfg.enable_particle_cull = cfg.enable_interp_throttle = false;
        cfg.native_prop_commands = cfg.parallel_scene = false;
        cfg.enable_hud_rt_cache = cfg.disable_3dsky = cfg.skip_skybox_lua_pass = false;
        cfg.enable_skip_startup_workshop = cfg.skip_remote_loadingurl = cfg.skip_fastdl_sounds = false;
    }
}
Config defaults() {
    Config c;
    c.ui_russian = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN;
    return c;
}
std::string trim(std::string_view s) {
    auto b=s.find_first_not_of(" \t\r\n");
    if (b==s.npos) return {};
    return std::string(s.substr(b, s.find_last_not_of(" \t\r\n")-b+1));
}
std::string indexKey(std::string section,const std::string& key) {
    section+='.';
    section+=key;
    for (char& c:section) if (c>='A' && c<='Z') c+='a'-'A';
    return section;
}
enum class Read { Missing, Invalid, Ok };
struct Document {
    std::unordered_map<std::string,std::string> entries;
    std::vector<std::string> lines;
    std::unordered_map<std::string, size_t> position;
    Read read(const std::wstring& path) {
        HANDLE h=CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_DELETE,
                            nullptr,OPEN_EXISTING,FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        if (h==INVALID_HANDLE_VALUE)
            return GetLastError()==ERROR_FILE_NOT_FOUND ? Read::Missing : Read::Invalid;
        LARGE_INTEGER size{};
        bool ok=GetFileSizeEx(h,&size) && size.QuadPart>0 && size.QuadPart<262144;
        std::string buf;
        if (ok) {
            buf.resize(size_t(size.QuadPart));
            DWORD got=0;
            ok=ReadFile(h,buf.data(),DWORD(buf.size()),&got,nullptr) && got==buf.size();
        }
        CloseHandle(h);
        if (!ok || buf.find('\0')!=buf.npos) return Read::Invalid;
        size_t at=buf.starts_with("\xEF\xBB\xBF") ? 3 : 0;
        std::string section;
        while (at<buf.size()) {
            size_t end=buf.find('\n',at);
            auto raw=buf.substr(at,end-at);
            if (!raw.empty() && raw.back()=='\r') raw.pop_back();
            lines.push_back(raw);
            at=end==buf.npos ? buf.size() : end+1;
            auto line=trim(raw);
            if (line.empty() || line[0]==';' || line[0]=='#') continue;
            if (line[0]=='[' && line.back()==']') {
                section=trim(line.substr(1,line.size()-2));
                continue;
            }
            auto eq=line.find('=');
            if (eq==line.npos || section.empty()) return Read::Invalid;
            auto k=indexKey(section,trim(line.substr(0,eq)));
            auto value=line.substr(eq+1);
            entries[k]=trim(value.substr(0,value.find_first_of(";#")));
            position[k]=lines.size()-1;
        }
        return Read::Ok;
    }

    bool parse(Config& c) const {
        auto it=entries.find("general.preset");
        bool recognized=it!=entries.end();
        if (recognized) {
            const auto* p=it->second.c_str();
            if (!_stricmp(p,"MaxFPS") || !_stricmp(p,"Performance")) c.preset=TurboPreset::MaxFPS;
            else if (!_stricmp(p,"Extreme")) c.preset=TurboPreset::Extreme;
            else if (!_stricmp(p,"Balanced")) c.preset=TurboPreset::Balanced;
            else if (!_stricmp(p,"Custom")) c.preset=TurboPreset::Custom;
            else if (!_stricmp(p,"Quality")) c.preset=TurboPreset::Quality;
            else return false;
        } else if (auto old=entries.find("engine.aggressivedarkrpvisuals");old!=entries.end()) {
            c.preset=old->second=="1" ? TurboPreset::MaxFPS : TurboPreset::Quality;
            recognized=true;
        }
        if (auto v=entries.find("general.schema"); v!=entries.end() && v->second!="7") return false;
        for (auto& f:fields) {
            auto entry=entries.find(indexKey(f.section,f.key));
            if (entry==entries.end()) continue;
            recognized=true;
            auto& val=entry->second;
            int n=0;
            if (f.toggle && !_stricmp(val.c_str(),"true")) n=1;
            else if (f.toggle && !_stricmp(val.c_str(),"false")) n=0;
            else {
                auto end=val.data()+val.size();
                auto result=std::from_chars(val.data(),end,n);
                if (result.ec!=std::errc{} || result.ptr!=end || (f.toggle && n!=0 && n!=1)) return false;
            }
            f.set(c,n);
        }
        normalize(c);
        return recognized;
    }

    // Update existing lines in place. Insert absent keys into their proper
    // sections, retaining unrecognised extensions and the user's comments.
    std::string encode(const Config& c) const {
        auto out=lines;
        std::vector<std::pair<std::string,std::vector<std::string>>> missing;
        auto put=[&](std::string sec,std::string name,std::string value) {
            auto hit=position.find(indexKey(sec,name));
            std::string line=name+'='+value;
            if (hit!=position.end()) {
                auto& old=out[hit->second];
                auto comment=old.find_first_of(";#",old.find('=')+1);
                if (comment!=old.npos) line+=' '+old.substr(comment);
                old=std::move(line);
                return;
            }
            if (missing.empty() || sec!=missing.back().first) missing.emplace_back(sec,std::vector<std::string>{});
            missing.back().second.push_back(std::move(line));
        };
        put("General","Schema","7");
        put("General","Preset",TurboPresetName(c.preset));
        for (auto& f:fields) put(f.section,f.key,std::to_string(f.get(c)));
        for (auto& [sec,add]:missing) {
            auto section="["+sec+"]";
            auto where=std::find_if(out.begin(),out.end(),[&](const auto& s){
                auto t=trim(s);
                return !t.empty() && t.front()=='[' && t.back()==']' &&
                    !_stricmp(trim(t.substr(1,t.size()-2)).c_str(),sec.c_str());
            });
            if (where==out.end()) {
                if (!out.empty()) out.emplace_back();
                out.push_back(section);
                where=out.end();
            } else ++where;
            out.insert(where,add.begin(),add.end());
        }
        std::string text;
        for (auto& s:out) { text+=s; text+="\r\n"; }
        return text;
    }
};

std::wstring path(bool profile=false) {
    return std::wstring(g_moduleDir)+(profile ? L"\\gmod_turbo.profile.ini" : L"\\gmod_turbo.ini");
}
bool commitFile(const std::wstring& target,const std::string& data) {
    if (data.empty() || data.size()>=262144) return false;
    auto tmp=target+L"."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(GetTickCount64())+L".tmp";
    HANDLE file=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    DWORD wrote=0;
    bool ok=WriteFile(file,data.data(),DWORD(data.size()),&wrote,nullptr) && wrote==data.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok) ok=MoveFileExW(tmp.c_str(),target.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=FALSE;
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

std::mutex writer;
SRWLOCK snapshotLock=SRWLOCK_INIT;
Config active{}, boot{};
bool initialized=false;
std::atomic<bool> pending{false};
void publish(const Config& c) {
    if (!initialized) { boot=c; initialized=true; }
    bool restart=boot.preset==TurboPreset::Quality && c.preset!=TurboPreset::Quality;
    for (auto& f:fields) {
        if (f.policy==Boot && f.get(boot)!=f.get(c)) restart=true;
        if (f.policy==Install && !f.get(boot) && f.get(c)) restart=true;
    }
    AcquireSRWLockExclusive(&snapshotLock);
    active=c;
    pending.store(restart);
    frame::pipeline.store(c.pipeline_static_props);
    frame::parallel.store(c.parallel_projection);
    frame::enabled.store(c.frame_profile);
    g_configEpoch.fetch_add(1,std::memory_order_release);
    ReleaseSRWLockExclusive(&snapshotLock);
}
bool apply(Config c) {
    if (unsigned(c.preset)>unsigned(TurboPreset::Custom)) return false;
    normalize(c);
    Document doc;
    auto state=doc.read(path());
    if (state==Read::Invalid) return false;
    if (state==Read::Ok) {
        Config check=defaults();
        if (!doc.parse(check)) return false;
        // Preserve a user's edits since the last load. Comments and unknown
        // fields can be merged in place, known values require reloading first.
        if (initialized) {
            if (check.preset!=active.preset) return false;
            for (const auto& field:fields)
                if (field.get(check)!=field.get(active)) return false;
        }
        if (!doc.entries.contains("general.schema")) {
            auto bak=path()+L".before-v7";
            if (!CopyFileW(path().c_str(),bak.c_str(),TRUE) && GetLastError()!=ERROR_FILE_EXISTS) return false;
        }
    }
    if (!commitFile(path(),doc.encode(c))) return false;
    publish(c);
    EnginePatch_RequestApplyCVars();
    return true;
}
} // namespace

std::atomic<uint64_t> g_configEpoch{1};
void TurboRefreshSnapshot(TurboConfig& local,uint64_t& epoch) {
    AcquireSRWLockShared(&snapshotLock);
    local=active;
    epoch=g_configEpoch.load(std::memory_order_relaxed);
    ReleaseSRWLockShared(&snapshotLock);
}
bool TurboRestartPending() { return pending.load(); }
bool TurboApplyConfig(const TurboConfig& next) {
    std::lock_guard guard(writer);
    return apply(next);
}
bool TurboSelectPreset(TurboPreset p) {
    std::lock_guard guard(writer);
    Config c=active;
    c.preset=p;
    if (p==TurboPreset::Balanced || p==TurboPreset::MaxFPS || p==TurboPreset::Extreme) {
        c.native_prop_commands=c.parallel_scene=true;
        c.enable_hiz_occlusion=c.enable_staticprop_cull=true;
        c.enable_bone_cache=c.enable_particle_cull=c.enable_interp_throttle=p!=TurboPreset::Balanced;
        c.enable_smart_shadows=c.disable_3dsky=c.skip_skybox_lua_pass=c.enable_hud_rt_cache=false;
    }
    return apply(c);
}
bool TurboResetConfig() { return TurboApplyConfig(defaults()); }
bool TurboExportConfig() {
    std::lock_guard guard(writer);
    return commitFile(path(true),Document{}.encode(active));
}
bool TurboImportConfig() {
    std::lock_guard guard(writer);
    Document d;
    auto c=defaults();
    return d.read(path(true))==Read::Ok && d.parse(c) && apply(c);
}
bool TurboReloadConfig() {
    std::lock_guard guard(writer);
    auto c=defaults();
    Document doc;
    auto state=doc.read(path());
    bool ok=state==Read::Ok && doc.parse(c);
    if (!ok) {
        if (initialized) return false;
        c=defaults();
        normalize(c);
        if (state==Read::Missing) ok=commitFile(path(),Document{}.encode(c));
    }
    publish(c);
    TurboLog("Config 7 | %s preset=%s DXVK=%d localAddons=%d restart=%d",
             ok ? "loaded" : "fallback",TurboPresetName(c.preset),c.use_dxvk,
             !c.enable_skip_startup_workshop,TurboRestartPending());
    return ok;
}
void TurboLoadConfig() { TurboReloadConfig(); }
void TurboSaveConfig() { TurboApplyConfig(g_cfg); }
