#pragma once
#include "ui_catalog.h"
#include <cwchar>

namespace ui {

enum Action { None=-1, Find=100, Close, Back, Forward, Lang, Accept, Cancel, Nav=120 };
enum class Prompt { No, Custom, Export, Import, Reset };
enum class Notice { No, Saved, Imported, Exported, Reset, FailedSave, FailedImport, FailedExport };
inline constexpr Label noticeText[]={
    {L"",L""},
    {L"Settings saved",L"Настройки сохранены"},
    {L"Settings imported",L"Настройки импортированы"},
    {L"Saved to gmod_turbo.profile.ini",L"Сохранено в gmod_turbo.profile.ini"},
    {L"Defaults restored",L"Настройки восстановлены"},
    {L"Save failed. Check write access to the game folder.",L"Не удалось сохранить. Проверьте доступ к папке игры."},
    {L"Import failed. Check gmod_turbo.profile.ini.",L"Ошибка импорта. Проверьте gmod_turbo.profile.ini."},
    {L"Export failed. Check write access to the game folder.",L"Ошибка экспорта. Проверьте доступ к папке игры."}
};

inline constexpr int rows=6;
inline constexpr Rect pageArea{242,90,690,494}, searchBox{580,25,292,40},
    closeBox{894,26,38,38}, langBox{18,589,178,40}, prevBox{845,92,38,34}, nextBox{894,92,38,34},
    yesBox{594,388,186,46},noBox{394,388,181,46};
inline Rect side(int i) { return {16,101+i*54+(i>=2?25:0)+(i>=6?24:0),182,44}; }
inline Rect row(int i) { return {244,140+i*50,686,49}; }
inline Rect choice(int i) { return {242,99+i*116,690,101}; }
inline Rect quick(int i) {
    if (i==0) return {242,90,690,92};
    return {242,404+(i-1)*60,690,60};
}
inline constexpr int trackX=657, trackW=170;
inline bool slider(const Entry& e) { return e.number && e.kind!=Kind::Hyper; }
inline int limit(Kind kind,bool high) {
    if (kind==Kind::Volume) return high?100:0;
    if (kind==Kind::Spike) return high?500:12;
    return high?1000:-2;
}
inline int valueFor(Kind kind,int x) {
    int lo=limit(kind,false),hi=limit(kind,true);
    if (kind==Kind::Fps) {
        if(x<=trackX+5) return -2;
        if(x<=trackX+15) return -1;
        if(x<=trackX+25) return 0;
        return std::clamp((x-trackX-25)*1000/(trackW-25),1,1000);
    }
    return lo+std::clamp(((x-trackX)*(hi-lo)+trackW/2)/trackW,0,hi-lo);
}
inline int positionFor(Kind kind,int value) {
    if (kind==Kind::Fps) return value<=0 ? (value+2)*11 : 25+value*(trackW-25)/1000;
    return (value-limit(kind,false))*trackW/(limit(kind,true)-limit(kind,false));
}

inline bool match(const wchar_t* s,const wchar_t* query) {
    if(!*s) return false;
    return FindNLSStringEx(LOCALE_NAME_INVARIANT,FIND_FROMSTART|NORM_IGNORECASE,s,-1,query,-1,
                           nullptr,nullptr,nullptr,0)>=0;
}

struct Controls {
    Page page=Overview, beforeSearch=Overview;
    int list[entryCount]{},count=0;
    wchar_t query[25]{};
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

    void refresh(const TurboConfig& cfg) {
        count=enabled=conflicts=0;
        for(int i=0;i<entryCount;++i) {
            auto& e=entries[i];
            if (e.active(cfg)) {
                enabled++;
                if(e.conflict(cfg)) ++conflicts;
            }
            if((page==Search && (!*query || match(e.title.en,query) || match(e.title.ru,query) ||
                match(e.meta().key,query) || match(e.desc.en,query) || match(e.desc.ru,query))) ||
                (page==Active && e.active(cfg)) || page==e.page)
                list[count++]=i;
        }
        if(page==Overview || page==Profiles) count=4;
        cursor=std::clamp(cursor,0,std::max(0,count-1));
        offset=cursor/rows*rows;
    }
    bool general() const { return page==Overview || page==Profiles; }
    void go(Page p) {
        if(p==Search && page!=Search) beforeSearch=page;
        if(p!=Search) *query=0;
        page=p; typing=p==Search; feedback=moving=None;
        cursor=offset=0; hover=held=drag=None;
        focus=false; dirty=true; prompt=Prompt::No;
        refresh(g_cfg);
    }
    void edit(wchar_t ch) {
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
                std::clamp(value,limit(e.kind,false),limit(e.kind,true));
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
        if (general() || prompt!=Prompt::No || count<=rows) return;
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
        if(id==Find) {go(Search);return;}
        if(id==Close) {closing=true;return;}
        if(id==Back || id==Forward) {step(id==Back?-1:1);return;}
        if(id==Lang) {
            TurboConfig next=g_cfg;
            next.ui_russian=!next.ui_russian;
            message(TurboApplyConfig(next));return;
        }
        if(id<0 || id>=count)return;
        cursor=id;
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
            if(!direction) direction=1;
            int tick=e.kind==Kind::Volume?5:1;
            saveValue(key,value+direction*tick);
        } else if(e.kind==Kind::Import) ask(Prompt::Import,key);
        else if(e.kind==Kind::Export) ask(Prompt::Export,key);
        else if(e.kind==Kind::Reset) ask(Prompt::Reset,key);
        else {
            if(direction && e.enabled(g_cfg)==(direction>0))return;
            saveValue(key);
        }
    }
    void key(int vk,bool ctrl=false,bool shift=false) {
        if(closing)return;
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
            if(page==Search) go(beforeSearch);
            else if(page==Active)go(Overview);
            else closing=true;
        } else if(ctrl && vk=='F') go(Search);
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
            if(count) activate(cursor);
        }
    }
    int hit(int x,int y) const {
        if(prompt!=Prompt::No) {
            if(yesBox.contains(x,y))return Accept;
            if(noBox.contains(x,y))return Cancel;
            return None;
        }
        if(searchBox.contains(x,y))return Find;
        if(closeBox.contains(x,y))return Close;
        if(langBox.contains(x,y))return Lang;
        for(int i=0;i<PageCount;i++) if(side(i).contains(x,y))return Nav+i;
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
        int id=hit(x,y);
        if(hover!=id || down || up) {
            hover=id;dirty=true;
            if(id!=None)focus=false;
            if(id>=0 && id<count && drag==None)cursor=id;
        }
        if(down) {
            held=id;
            if(!general() && id>=0 && id<count && slider(entries[list[id]]) && x>=trackX-10) drag=id;
        }
        if(drag!=None) {
            auto& e=entries[list[drag]];
            int v=valueFor(e.kind,x);
            if(preview!=v) {preview=v;dirty=true;}
            if(up) {
                cursor=drag;drag=held=None;
                saveValue(list[cursor],preview);
            }
        } else if(up) {
            int old=held;held=None;
            if(old==id && id!=None) {
                if(!general() && id>=0 && id<count && slider(entries[list[id]])) {
                    cursor=id;focus=true;
                } else activate(id);
            }
        }
    }
};
} // namespace ui
