#pragma once
#include "ui_updates.h"
#include <cwchar>

namespace ui {

enum Action { None=-1, Find=100, Close, Back, Forward, Lang, Accept, Cancel, Explain, Nav=120 };
static_assert(entryCount<=Find);
enum class Prompt { No, Custom, Export, Import, Reset, Hotkeys, Restart };
enum class Notice { No, Saved, Imported, Exported, Reset, FailedSave, FailedImport, FailedExport, FailedRequest };
inline constexpr Label noticeText[]={
    {L"",L""},
    {L"Settings saved",L"Настройки сохранены"},
    {L"Settings imported",L"Настройки импортированы"},
    {L"Saved to gmod_turbo.profile.ini",L"Сохранено в gmod_turbo.profile.ini"},
    {L"Defaults restored",L"Настройки восстановлены"},
    {L"Save failed. Reload the INI or check write access.",L"Ошибка записи. Перечитайте INI или проверьте права."},
    {L"Import failed. Check gmod_turbo.profile.ini.",L"Ошибка импорта. Проверьте gmod_turbo.profile.ini."},
    {L"Export failed. Check write access to the game folder.",L"Ошибка экспорта. Проверьте доступ к папке игры."},
    {L"Update action unavailable. Try again.",L"Действие недоступно. Повторите попытку."}
};

inline constexpr int rows=6;
inline constexpr Rect pageArea{242,90,690,494}, searchBox{580,25,292,40},
    closeBox{894,26,38,38}, langBox{18,589,178,40}, prevBox{845,92,38,34}, nextBox{894,92,38,34},
    yesBox{594,388,186,46},noBox{394,388,181,46};
inline constexpr Rect side(int i) { return {16,82+i*43+(i>=Graphics?10:0)+(i>=Preferences?10:0),182,41}; }
static_assert(side(PageCount-1).y+side(PageCount-1).h<=536);
inline Rect row(int i) { return {244,140+i*50,686,49}; }
inline Rect choice(int i) { return {242,99+i*116,690,101}; }
inline Rect quick(int i) {
    if (i==0) return {242,90,690,92};
    return {242,404+(i-1)*60,690,60};
}
inline constexpr int trackX=657, trackW=170;
inline constexpr Rect explainBox{242,544,690,38};
inline bool slider(const Entry& e) { return e.number && e.kind!=Kind::Hyper; }
inline int minimumManual(const Entry& e) {
    return e.number==&TurboConfig::threadpool_max_threads ? 4 :
           e.number==&TurboConfig::workshop_extract_threads ? 2 : 1;
}
inline int valueFor(const Entry& e,int x) {
    auto [key,timing,lo,hi,section]=e.meta();
    x=std::clamp(x-trackX,0,trackW);
    if (e.kind==Kind::Fps) {
        if(x<=5) return -2;
        if(x<=15) return -1;
        if(x<=25) return 0;
        return std::clamp((x-25)*hi/(trackW-25),1,hi);
    }
    if(e.kind==Kind::Auto) {
        if(x<=8)return 0;
        lo=minimumManual(e);
        return lo+((x-9)*(hi-lo)+(trackW-9)/2)/(trackW-9);
    }
    return lo+(x*(hi-lo)+trackW/2)/trackW;
}
inline int positionFor(const Entry& e,int value) {
    auto [key,timing,lo,hi,section]=e.meta();
    if(e.kind==Kind::Fps) return value<=0 ? (value+2)*11 : 25+(value*(trackW-25)+hi/2)/hi;
    if(e.kind==Kind::Auto) {
        if(!value)return 0;
        lo=minimumManual(e);
        return 9+((std::max(lo,value)-lo)*(trackW-9)+(hi-lo)/2)/(hi-lo);
    }
    return ((value-lo)*trackW+(hi-lo)/2)/(hi-lo);
}

inline bool match(const wchar_t* s,const wchar_t* query) {
    if(!*s) return false;
    return FindNLSStringEx(LOCALE_NAME_INVARIANT,FIND_FROMSTART|NORM_IGNORECASE,s,-1,query,-1,
                           nullptr,nullptr,nullptr,0)>=0;
}

struct Controls {
    Page page=Overview, beforeSearch=Overview;
    int beforeCursor=0;
    int list[entryCount]{},count=0;
    wchar_t query[64]{}, digits[10]{};
    bool entering=false,invalid=false;
    int cursor=0, offset=0, hover=None, held=None, drag=None, preview=0;
    bool typing=false,focus=false,dirty=true,closing=false,click=false;
    Prompt prompt=Prompt::No;
    Notice notice=Notice::No;
    int pending=None;
    bool confirm=false;
    uint64_t deadline=0,now=0;
    int feedback=None;
    uint64_t feedbackUntil=0,slideEnd=0;
    int moving=None;
    int enabled=0,conflicts=0;
    UpdatePanel update;

    void syncUpdates() {
        auto phase=update.data.phase;
        if(!update.sync())return;
        dirty=true;
        if(page!=Updates)return;
        count=update.count;
        if(phase!=update.data.phase) {
            cursor=0;
            focus=false;
        }
        hover=held=feedback=None;
        prompt=Prompt::No;
    }
    void sendUpdate(UpdateAction action) {
        notice=Notice::No;
        if(update.revision!=updates::revision() || !updates::request(action)) {
            notice=Notice::FailedRequest;deadline=now+4800;
        } else click=true;
        dirty=true;
    }

    void refresh(const TurboConfig& cfg) {
        count=enabled=conflicts=0;
        for(int i=0;i<entryCount;++i) {
            auto& e=entries[i];
            bool on=e.active(cfg);
            bool conflict=on && e.issue(cfg).status==Entry::Conflict;
            if(on)++enabled;
            if(conflict)++conflicts;
            if((page==Search && (!*query || match(e.title.en,query) || match(e.title.ru,query) ||
                match(e.meta().key,query) || match(e.desc.en,query) || match(e.desc.ru,query))) ||
                (page==Active && on) || page==e.page) {
                // Keep actionable conflicts and exact INI key matches at the top.
                bool first=page==Active ? conflict : page==Search && *query && !_wcsicmp(query,e.meta().key);
                int slot=first?(page==Active?conflicts-1:0):count;
                if(slot<count)std::move_backward(list+slot,list+count,list+count+1);
                list[slot]=i;++count;
            }
        }
        if(page==Overview || page==Profiles) count=4;
        if(page==Updates)count=update.count;
        cursor=std::clamp(cursor,0,std::max(0,count-1));
        offset=cursor/rows*rows;
        if(page==Active)cancelPointer();
    }
    // The details strip links a disabled setting to the switch that controls it.
    int dependency(int index=None) const {
        if(general() || !count || entering || prompt!=Prompt::No)return None;
        auto& e=entries[list[index==None?cursor:index]];
        auto issue=e.issue(g_cfg);
        if(!issue.message)return None;
        for(int i=0;i<entryCount;++i) {
            if(issue.parent && entries[i].toggle==issue.parent)return i;
            if(!issue.parent && (e.toggle==&TurboConfig::pipeline_static_props || e.toggle==&TurboConfig::native_prop_commands)
                && entries[i].kind==Kind::Projection)return i;
        }
        return None;
    }
    void jump() {
        int target=dependency();
        if(target==None)return;
        go(entries[target].page);
        for(int i=0;i<count;++i)if(list[i]==target){move(i);return;}
    }
    bool general() const { return page==Overview || page==Profiles || page==Updates; }
    void go(Page p,bool returning=false) {
        if(p==Search && page!=Search) {beforeSearch=page;beforeCursor=cursor;}
        if(p!=Search) *query=0;
        page=p; typing=p==Search; entering=false; feedback=moving=None;
        cursor=returning?beforeCursor:0;offset=0;hover=held=drag=None;
        focus=false; dirty=true; prompt=Prompt::No;
        if(page==Updates)syncUpdates();
        refresh(g_cfg);
    }
    void beginEntry() {
        *digits=0;invalid=false;entering=true;dirty=true;notice=Notice::No;
        focus=true;hover=held=drag=None;
    }
    void submitNumber() {
        auto& e=entries[list[cursor]];
        const auto m=e.meta();
        wchar_t* end=nullptr;
        long value=std::wcstol(digits,&end,10);
        invalid=!digits[0] || *end || value<m.lo || value>m.hi ||
                (e.kind==Kind::Auto && value && value<minimumManual(e));
        dirty=true;
        if(invalid)return;
        entering=false;
        saveValue(list[cursor],int(value));
    }
    void edit(wchar_t ch) {
        if(entering) {
            auto n=wcslen(digits);
            if(ch==VK_BACK && n)digits[n-1]=0;
            else if(n<std::size(digits)-1 && ((ch>=L'0' && ch<=L'9') ||
                     (!n && ch==L'-' && entries[list[cursor]].kind==Kind::Fps))) {
                digits[n]=ch;digits[n+1]=0;
            } else return;
            invalid=false;dirty=true;return;
        }
        if (!typing || prompt!=Prompt::No) return;
        auto n=wcslen(query);
        if(held!=None || drag!=None)return;
        if(ch==VK_BACK) {
            if(n) query[n-1]=0;
        } else if(ch>=32 && ch<0xD800 && n<std::size(query)-1) {
            query[n]=ch;query[n+1]=0;
        } else return;
        cursor=offset=0;hover=held=drag=None;dirty=true;
        refresh(g_cfg);
    }
    void message(bool result,Notice ok=Notice::Saved,Notice bad=Notice::FailedSave) {
        notice=result?ok:bad;deadline=now+(result?2200:5200);
        click=result;dirty=true;
        refresh(g_cfg);
    }
    void saveValue(int id,int value=0,bool custom=false) {
        const auto& e=entries[id];
        if(!custom && e.customRequired(g_cfg)) {
            ask(Prompt::Custom,id);return;
        }
        TurboConfig next=g_cfg;
        if(custom) next.preset=TurboPreset::Custom;
        if(e.toggle) next.*e.toggle=!(next.*e.toggle);
        else if(e.number) {
            next.*e.number=e.kind==Kind::Hyper ? int(!next.fastjoin_mode) :
                std::clamp(value,e.meta().lo,e.meta().hi);
        } else return;
        if(e.number && next.*e.number==g_cfg.*e.number)return;
        bool saved=TurboApplyConfig(next);
        if(saved && (e.kind==Kind::Toggle || e.kind==Kind::Hyper) && page!=Active) {
            moving=id;
            slideEnd=now+110;
        }
        message(saved);
    }
    void ask(Prompt kind,int id) {
        prompt=kind;pending=id;confirm=false;
        dirty=true;hover=held=drag=None;typing=false;notice=Notice::No;
    }
    void finish(bool accepted) {
        auto current=prompt;
        prompt=Prompt::No;dirty=true;hover=held=drag=None;
        typing=page==Search;
        if(!accepted) return;
        if(current==Prompt::Restart)sendUpdate(UpdateAction::Restart);
        if(current==Prompt::Hotkeys && g_cfg.enable_hotkeys) saveValue(pending);
        if(current==Prompt::Custom) saveValue(pending,0,true);
        if(current==Prompt::Export) message(TurboExportConfig(),Notice::Exported,Notice::FailedExport);
        if(current==Prompt::Import) message(TurboImportConfig(),Notice::Imported,Notice::FailedImport);
        if(current==Prompt::Reset) message(TurboResetConfig(),Notice::Reset);
    }
    void move(int n) {
        if(!count)return;
        cursor=(cursor+n+count)%count;
        offset=cursor/rows*rows;
        focus=true;hover=held=drag=None;dirty=true;
    }
    void step(int delta) {
        if(page==Updates && prompt==Prompt::No && held==None) {
            if(update.step(delta))dirty=true;
            return;
        }
        if (general() || entering || drag!=None || held!=None || prompt!=Prompt::No || count<=rows) return;
        int target=offset+delta*rows;
        if (target<0 || target>=count)return;
        cursor=offset=target;hover=held=drag=None;dirty=true;
    }
    void activate(int id,int direction=0) {
        if(id==None)return;
        dirty=true;feedback=id;feedbackUntil=now+110;
        if(prompt!=Prompt::No) {
            if(id==Accept || id==Cancel) finish(id==Accept);
            return;
        }
        if(id>=Nav && id<Nav+int(PageCount)) {go(Page(id-Nav));return;}
        if(id==Explain) {jump();return;}
        if(id==Find) {if(page==Search)*query=0;go(Search);return;}
        if(id==Close) {closing=true;return;}
        if(id==Back || id==Forward) {step(id==Back?-1:1);return;}
        if(id==Lang) {
            TurboConfig next=g_cfg;
            next.ui_russian=!next.ui_russian;
            message(TurboApplyConfig(next));return;
        }
        if(id<0 || id>=count)return;
        cursor=id;
        if(page==Updates) {
            auto action=update.buttons[id].action;
            if(action==UpdateAction::Restart)ask(Prompt::Restart,id);
            else sendUpdate(action);
            return;
        }
        if(page==Overview) {
            constexpr Page targets[]={Profiles,Active,Loading,Preferences};
            go(targets[id]);return;
        }
        if(page==Profiles) {
            if(profiles[id].preset!=g_cfg.preset)
                message(TurboSelectPreset(profiles[id].preset));
            return;
        }
        int key=list[id];
        auto& e=entries[key];
        if(slider(e)) {
            int value=g_cfg.*e.number;
            if(!direction) {beginEntry();return;}
            int tick=e.kind==Kind::Volume?5:1;
            int next=value+direction*tick;
            if(e.kind==Kind::Auto && next>0 && next<minimumManual(e))
                next=direction>0?minimumManual(e):0;
            saveValue(key,next);
        } else if(e.kind==Kind::Import) ask(Prompt::Import,key);
        else if(e.kind==Kind::Export) ask(Prompt::Export,key);
        else if(e.kind==Kind::Reset) ask(Prompt::Reset,key);
        else {
            if(direction && e.enabled(g_cfg)==(direction>0))return;
            if(e.kind==Kind::Hotkeys && g_cfg.enable_hotkeys)ask(Prompt::Hotkeys,key);
            else saveValue(key);
        }
    }
    void key(int vk,bool ctrl=false,bool shift=false) {
        if(closing)return;
        if(entering) {
            if(vk==VK_ESCAPE) {entering=false;dirty=true;}
            else if(vk==VK_RETURN)submitNumber();
            return;
        }
        if(drag!=None || held!=None) {
            if(vk==VK_ESCAPE)cancelPointer();
            return;
        }
        if(prompt!=Prompt::No) {
            if(vk==VK_ESCAPE) finish(false);
            else if(vk==VK_LEFT || vk==VK_RIGHT || vk==VK_TAB) {confirm=!confirm;dirty=true;}
            else if(vk==VK_RETURN || vk==VK_SPACE) finish(confirm);
            return;
        }
        if(vk==VK_ESCAPE) {
            if(page==Search) go(beforeSearch,true);
            else if(page==Active)go(Overview);
            else closing=true;
        } else if(ctrl && vk==VK_RETURN) jump();
        else if(ctrl && vk=='F') activate(Find);
        else if(ctrl && vk=='L') activate(Lang);
        else if(vk==VK_TAB) {
            go(Page((int(page>=PageCount?Overview:page)+(shift?-1:1)+PageCount)%PageCount));
            focus=true;
        } else if(vk==VK_UP || vk==VK_DOWN) move(vk==VK_UP?-1:1);
        else if(vk==VK_PRIOR || vk==VK_NEXT) step(vk==VK_PRIOR?-1:1);
        else if(vk==VK_LEFT || vk==VK_RIGHT) {
            int delta=vk==VK_LEFT?-1:1;
            if(general())move(delta);
            else if(count) {
                if(shift && slider(entries[list[cursor]]))delta*=10;
                activate(cursor,delta);
            }
        } else if(vk==VK_RETURN || (vk==VK_SPACE && !typing)) {
            if(page==Updates && count && !focus && hover!=cursor) {
                // A new phase may have just replaced the focused button.
                focus=true;dirty=true;return;
            }
            if(count) activate(cursor);
        }
    }
    int hit(int x,int y) const {
        if(prompt!=Prompt::No) {
            if(yesBox.contains(x,y))return Accept;
            if(noBox.contains(x,y))return Cancel;
            return None;
        }
        if(explainBox.contains(x,y) && dependency()!=None)return Explain;
        if(searchBox.contains(x,y))return Find;
        if(closeBox.contains(x,y))return Close;
        if(langBox.contains(x,y))return Lang;
        for(int i=0;i<PageCount;i++) if(side(i).contains(x,y))return Nav+i;
        if(page==Updates) {
            if(update.first && notesPrev.contains(x,y))return Back;
            if(update.more() && notesNext.contains(x,y))return Forward;
            for(int i=0;i<update.count;++i)if(update.buttons[i].box.contains(x,y))return i;
            return None;
        }
        if(offset && prevBox.contains(x,y))return Back;
        if(offset+rows<count && nextBox.contains(x,y))return Forward;
        for(int i=0;i<rows && offset+i<count;++i) {
            auto r=page==Profiles?choice(i):page==Overview?quick(i):row(i);
            if(r.contains(x,y))return offset+i;
        }
        return None;
    }
    void cancelPointer() {
        if(hover!=None || held!=None || drag!=None)dirty=true;
        hover=held=drag=None;
    }
    void pointer(int x,int y,bool down,bool up) {
        if(entering) {
            if(down){entering=false;dirty=true;}
            return;
        }
        int id=hit(x,y);
        if(hover!=id || down || up) {
            hover=id;dirty=true;
            if(id!=None)focus=false;
            if(id>=0 && id<count && drag==None)cursor=id;
        }
        if(down) {
            held=id;
            if(!general() && id>=0 && id<count && slider(entries[list[id]]) && x>=trackX-10 && x<=trackX+trackW+9) drag=id;
        }
        if(drag!=None) {
            auto& e=entries[list[drag]];
            int v=valueFor(e,x);
            if(preview!=v) {preview=v;dirty=true;}
            if(up) {
                cursor=drag;drag=held=None;
                saveValue(list[cursor],preview);
            }
        } else if(up) {
            int old=held;held=None;
            if(old==id && id!=None) {
                if(!general() && id>=0 && id<count) {
                    auto& e=entries[list[id]];
                    if(slider(e)) {
                        cursor=id;focus=true;
                        if(x>trackX+trackW+9)beginEntry();
                        return;
                    }
                    if(x>=720 && x<855 && e.enabled(g_cfg) && dependency(id)!=None) {
                        cursor=id;jump();return;
                    }
                }
                activate(id);
            }
        }
    }
};
} // namespace ui
