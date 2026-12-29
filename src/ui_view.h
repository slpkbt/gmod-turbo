#pragma once
#include "ui_controls.h"
#include "ui_stats.h"

namespace ui {

// Average Present intervals, one point per quarter second, only while Overview is open.
struct History {
    static constexpr int capacity=100;
    float points[capacity]{}, spans[capacity]{};
    int count=0, frames=0;
    uint64_t start=0;
    float duration() const {
        float sum=0;
        for(int i=0;i<count;++i)sum+=spans[i];
        return sum;
    }
    void append(float ms,float seconds=.25f) {
        if(count==capacity) {
            std::memmove(points,points+1,sizeof(float)*(capacity-1));
            std::memmove(spans,spans+1,sizeof(float)*(capacity-1));--count;
        }
        spans[count]=seconds;points[count++]=ms;
    }
    bool sample(uint64_t now) {
        if(!start) {start=now;frames=0;return false;}
        if(now-start>1500) {start=now;frames=0;count=0;return true;}
        ++frames;
        if(now-start<250)return false;
        append(float(now-start)/frames,float(now-start)*.001f);
        start=now;frames=0;
        return true;
    }
};

struct View {
    Canvas& c;
    Controls& ui;
    History& history;
    const TurboConfig& cfg;
    bool restart;

    uint32_t fill(int id,uint32_t base) const {
        if(ui.held==id || (ui.feedback==id && ui.now<ui.feedbackUntil))
            return mix(base,accent,.23f);
        if(ui.hover==id)return mix(base,accent,.12f);
        return base;
    }
    bool focused(int id) const { return ui.focus && ui.cursor==id; }
    void iconButton(Rect r,int action,Icon glyph,bool active=true) {
        c.box(r,active?fill(action,panel):bg,8);
        icon(c,glyph,r.x+(r.w-20)/2,r.y+(r.h-20)/2,active?text:line);
    }
    void header() {
        c.box({0,0,width,height},bg);
        c.box({0,0,214,height},rail);
        c.box({213,0,1,height},line);
        mark(c,23,34);
        c.label({72,24,132,40},L"GMod Turbo",Heading);
        c.label({242,19,327,50},pages[ui.page].name.get(),Title);
        c.panelBox(searchBox,fill(Find,panel),ui.typing?accent:line,9);
        icon(c,Icon::Search,595,35,ui.typing?accent:muted);
        if(!ui.typing) {
            c.label({625,25,174,40},tr(L"Search settings",L"Поиск настроек"),Body,muted);
            c.box({806,33,56,24},line,5);
            c.label({806,33,56,24},L"Ctrl + F",Tag,muted,DT_CENTER);
        } else {
            wchar_t value[sizeof(ui.query)/sizeof(wchar_t)+1]{};
            swprintf(value,std::size(value),ui.entering?L"%ls":L"%ls|",ui.query);
            SIZE sz{};
            auto old=SelectObject(c.dc,c.fonts[Body]);
            const wchar_t* first=value;
            while(*first && GetTextExtentPoint32W(c.dc,first,int(wcslen(first)),&sz) && sz.cx>c.p(227))++first;
            SelectObject(c.dc,old);
            c.label({625,25,232,40},first,Body,text);
        }
        iconButton(closeBox,Close,Icon::Cross);
        for(int i=0;i<PageCount;i++) {
            Rect r=side(i);
            bool on=ui.page==i || (ui.page==Active && i==Overview);
            uint32_t ink=on?accent:ui.hover==Nav+i?text:muted;
            c.box(r,fill(Nav+i,on?selected:rail),9);
            icon(c,pages[i].glyph,r.x+15,r.y+10,ink);
            c.label({r.x+49,r.y,132,r.h},pages[i].name.get(),Medium,ink);
            if(i==Updates && !on && ui.update.offered())c.dot(r.x+166,r.y+20,4,accent);
        }
        for(int y:{side(Graphics).y-7,side(Preferences).y-7})c.box({27,y,159,1},line);
        bool dxvk=g_stats.dxvk_active.load(std::memory_order_relaxed);
        c.dot(33,551,4,good);
        c.label({45,536,158,30},dxvk?L"7.0   /   DXVK":L"7.0   /   Direct3D 9",Tag,muted);
        c.box(langBox,fill(Lang,bg),8);
        c.label({33,589,86,40},tr(L"English",L"Русский"),Body);
        c.label({113,589,67,40},L"Ctrl + L",Tag,muted,DT_RIGHT);
    }
    void chart() {
        c.panelBox({242,199,690,189},panel,line);
        c.label({264,211,310,26},tr(L"Frame time",L"Время кадра"),Medium);
        auto ms=tr(L"ms",L"мс");
        wchar_t value[64]{};
        if(history.count) {
            swprintf(value,64,L"%.1f %ls",history.points[history.count-1],ms);
            c.label({533,211,139,26},value,Medium,accent,DT_RIGHT);
        }
        float top=history.count?2.f:16.67f;
        for(int i=0;i<history.count;i++)top=std::max(top,history.points[i]*1.1f);
        for(int i=0;i<3;i++) {
            c.box({317,254+i*42,356,1},line);
            swprintf(value,64,L"%.1f",top*(1-.5f*i));
            c.label({253,242+i*42,53,24},value,Small,muted,DT_RIGHT);
        }
        if(history.count>=2) {
            swprintf(value,64,tr(L"Last %.1f s",L"Последние %.1f с"),history.duration());
            c.label({317,350,182,25},value,Small,muted);
        }
        c.label({500,350,174,25},tr(L"Now",L"Сейчас"),Small,muted,DT_RIGHT);
        if(history.count<2) {
            c.label({301,266,356,60},tr(L"Collecting frame data…",L"Собираем данные о кадрах…"),Body,muted,DT_CENTER);
        } else {
            auto y=[&](int i){return 338-84*history.points[i]/top;};
            float x=672;
            const float span=history.duration()-history.spans[0];
            for(int i=history.count-1;i>0;--i) {
                float next=x-355.f*history.spans[i]/span;
                for(int a=c.p(next);a<c.p(x);++a) {
                    float sample=(a/c.s-next)/(x-next);
                    int start=c.p(y(i-1)+(y(i)-y(i-1))*sample);
                    int end=c.p(338);
                    for(int b=start;b<end;b++) {
                        auto& pixel=c.data[b*c.w+a];
                        pixel=mix(pixel,accent,0.17f*(end-b)/std::max(1,end-start));
                    }
                }
                c.segment(x,y(i),next,y(i-1),accent,1.8f);
                x=next;
            }
            c.dot(672,int(y(history.count-1)),4,accent);
        }
        c.box({694,220,1,146},line);
        auto fps=g_stats.last_avg_fps.load(std::memory_order_relaxed);
        auto low=g_stats.last_low1_fps.load(std::memory_order_relaxed);
        c.label({716,211,194,26},tr(L"Average FPS",L"Средний FPS"),Body,muted);
        swprintf(value,64,L"%.0f",fps);
        c.label({714,236,196,56},fps>0?value:L"—",Metric);
        c.label({716,300,194,26},tr(L"1% low",L"1% худших кадров"),Body,muted);
        swprintf(value,64,L"%.0f FPS",low);
        c.label({716,328,194,35},low>0?value:L"—",Heading);
    }
    void overview() {
        auto r=quick(0);
        auto& p=profile(cfg.preset);
        c.panelBox(r,fill(0,selected),focused(0)?accent:0x27536C);
        c.label({264,98,360,27},tr(L"Current profile",L"Активный профиль"),Body,accent);
        c.label({263,124,408,43},p.name.get(),Title,text);
        c.label({705,115,166,40},tr(L"Change profile",L"Сменить профиль"),Medium,accent,DT_RIGHT);
        icon(c,Icon::Next,887,125,accent);
        chart();
        c.panelBox({242,404,690,180},panel,line);
        wchar_t count[99]{},loading[99]{};
        swprintf(count,99,tr(L"%d in profile",L"В профиле %d"),ui.enabled);
        if(ui.conflicts)swprintf(count,99,tr(L"%d conflicts",L"Конфликтов %d"),ui.conflicts);
        double sec=g_stats.fastjoin_last_sec.load(std::memory_order_relaxed);
        if(sec>0)swprintf(loading,99,tr(L"Last join   %.1f s",L"Последний вход   %.1f с"),sec);
        const wchar_t* labels[]={tr(L"Optimizations",L"Оптимизации"),tr(L"Loading",L"Загрузка"),tr(L"Configuration",L"Конфигурация")};
        const wchar_t* right[]={count,sec>0?loading:tr(L"Join settings",L"Настройки входа"),
            tr(L"Import and export",L"Импорт и экспорт")};
        const Icon icons[]={Icon::Bolt,Icon::Rocket,Icon::Tune};
        for(int i=0;i<3;++i) {
            auto a=quick(i+1);
            if(i)c.box({264,a.y,646,1},line);
            auto tone=fill(i+1,panel);
            if(focused(i+1))c.panelBox(a.inset(3),tone,accent,9);
            else c.box(a.inset(3),tone,9);
            icon(c,icons[i],264,a.y+20,muted);
            c.label({300,a.y,283,60},labels[i],Medium);
            c.label({585,a.y,286,60},right[i],Body,i?muted:ui.conflicts?warn:good,DT_RIGHT);
            icon(c,Icon::Next,887,a.y+20,muted);
        }
    }
    void presets() {
        for(int i=0;i<4;++i) {
            auto& p=profiles[i];
            auto r=choice(i);
            bool chosen=cfg.preset==p.preset;
            c.panelBox(r,fill(i,chosen?selected:panel),focused(i)?accent:chosen?0x34789E:line);
            icon(c,p.glyph,266,r.y+40,chosen?accent:muted);
            c.label({306,r.y+13,424,33},p.name.get(),Heading,chosen?accent:text);
            c.label({306,r.y+50,590,35},p.desc.get(),Body,muted);
            if(chosen) {
                icon(c,Icon::Check,884,r.y+21,accent);
                c.label({734,r.y+15,138,29},tr(L"Selected",L"Выбран"),Tag,accent,DT_RIGHT);
            } else icon(c,Icon::Next,884,r.y+21,muted);
        }
        bool old=cfg.preset==TurboPreset::Extreme;
        c.label({244,554,680,30},old?
            tr(L"Legacy Extreme profile. Select a newer profile to replace it.",
               L"Активен старый профиль Extreme. Для замены выберите новый профиль."):
            !cfg.enable_cvar_enforcer?
            tr(L"Engine variables are off. Some profile settings will not apply.",
               L"Переменные движка отключены. Часть настроек профиля не применится."):
            tr(L"Switching profiles replaces visual settings. Export first to keep a copy.",
               L"Смена профиля меняет графику. Чтобы сохранить свою настройку, сделайте экспорт."),
               Small,old || !cfg.enable_cvar_enforcer?warn:muted);
    }
    void selector(const Entry& e,int idx,int y) {
        if(slider(e)) {
            int value=ui.drag==idx?ui.preview:cfg.*e.number;
            if(ui.entering && ui.cursor==idx) {
                auto m=e.meta();
                wchar_t range[64]{},number[24]{};
                if(e.kind==Kind::Auto && minimumManual(e)>1)
                    swprintf(range,64,tr(L"0 or %d–%d",L"0 или %d–%d"),minimumManual(e),m.hi);
                else swprintf(range,64,L"%d … %d",m.lo,m.hi);
                swprintf(number,24,L"%ls|",ui.digits);
                c.label({630,y-16,155,32},range,Tag,ui.invalid?error:muted,DT_RIGHT);
                c.panelBox({798,y-17,118,34},bg,ui.invalid?error:accent,7);
                c.label({803,y-16,103,32},number,Medium,text,DT_RIGHT);
                return;
            }
            int pos=std::clamp(positionFor(e,value),0,trackW);
            c.box({trackX,y-2,trackW,5},0x384761,2);
            c.box({trackX,y-2,pos,5},accent,2);
            c.dot(trackX+pos,y,ui.drag==idx?9:7,ui.drag==idx?accent:text);
            wchar_t val[32]{};
            if(e.kind==Kind::Fps && value<=0)swprintf(val,32,L"%ls",
                value==0?tr(L"No cap",L"Без лимита"):value==-1?tr(L"Auto",L"Авто"):tr(L"Game",L"Игра"));
            else if(e.kind==Kind::Auto && !value)swprintf(val,32,L"%ls",tr(L"Auto",L"Авто"));
            else if(e.kind==Kind::Projection)swprintf(val,32,L"%ls",value==0?tr(L"Off",L"Выкл."):
                value==1?tr(L"Auto",L"Авто"):tr(L"On",L"Вкл."));
            else swprintf(val,32,L"%d%ls",value,e.kind==Kind::Volume?L"%":
                e.kind==Kind::Spike?tr(L" ms",L" мс"):
                e.number==&TurboConfig::luajit_gc_budget_us?tr(L" µs",L" мкс"):
                e.number==&TurboConfig::stats_interval_sec?tr(L" s",L" с"):L"");
            c.label({838,y-16,78,32},val,Tag,accent,DT_RIGHT);
        } else if(e.kind==Kind::Language) {
            c.label({708,y-15,165,30},tr(L"English",L"Русский"),Medium,accent,DT_RIGHT);
            icon(c,Icon::Next,891,y-10,accent);
        } else if(e.kind==Kind::Export || e.kind==Kind::Import || e.kind==Kind::Reset) {
            icon(c,e.kind==Kind::Export?Icon::Upload:e.kind==Kind::Import?Icon::Download:Icon::Undo,
                 889,y-10,e.kind==Kind::Reset?warn:accent);
        } else {
            bool on=e.enabled(cfg);
            float part=on?1.f:0.f;
            if(ui.moving==ui.list[idx] && ui.now<ui.slideEnd) {
                float t=std::min(1.f,(ui.slideEnd-ui.now)/110.f);
                part=on?1.f-t*t:t*t;
            }
            c.box({871,y-11,40,22},mix(0x43516A,accent,part),11);
            c.dot(882+int(part*18+.5f),y,8,part>=.5f?bg:text);
        }
    }
    void options() {
        wchar_t info[128]{};
        if(ui.page==Search)swprintf(info,128,tr(L"%d results",L"Найдено %d"),ui.count);
        else if(ui.page==Active)swprintf(info,128,tr(L"%d in profile   /   %d conflicts",L"В профиле %d   /   Конфликтов %d"),ui.enabled,ui.conflicts);
        else swprintf(info,128,tr(L"Profile   /   %ls",L"Профиль   /   %ls"),profile(cfg.preset).name.get());
        c.label({244,92,470,34},info,Body,muted);
        if(ui.count>rows) {
            swprintf(info,128,L"%d  /  %d",ui.offset/rows+1,(ui.count+rows-1)/rows);
            c.label({718,92,106,34},info,Medium,muted,DT_RIGHT);
            iconButton(prevBox,Back,Icon::Prev,ui.offset>0);
            iconButton(nextBox,Forward,Icon::Next,ui.offset+rows<ui.count);
        }
        if(!ui.count) {
            icon(c,Icon::Search,577,262,accent);
            c.label({242,302,690,38},ui.page==Search?tr(L"No matching settings",L"Настройки не найдены"):
                    tr(L"No enabled optimizations",L"Нет включённых оптимизаций"),Heading,text,DT_CENTER);
            c.label({242,346,690,30},ui.page==Search?
              tr(L"Try a shorter term in English or Russian.",L"Попробуйте более короткий запрос на русском или английском."):
              tr(L"Press Esc to return.",L"Нажмите Esc для возврата."),Body,muted,DT_CENTER);
            return;
        }
        int n=std::min(rows,ui.count-ui.offset);
        c.panelBox({242,138,690,n*50+3},panel,line);
        int current=ui.drag!=None?ui.drag:ui.hover>=0 && ui.hover<ui.count?ui.hover:ui.cursor;
        for(int j=0;j<n;++j) {
            auto r=row(j);int id=ui.offset+j;
            auto& e=entries[ui.list[id]];
            auto ink=fill(id,current==id?hover:panel);
            if(j)c.box({264,r.y-1,646,1},line);
            if(focused(id)) c.panelBox(r.inset(2),ink,accent,9);
            else c.box(r.inset(2),ink,9);
            c.label({264,r.y,slider(e)?365:370,r.h},e.title.get(),Medium);
            if(!slider(e) && e.kind!=Kind::Language) {
                auto status=e.enabled(cfg)?e.issue(cfg).status:Entry::Ready;
                auto hint=status==Entry::Conflict?tr(L"Conflict",L"Конфликт"):
                    status==Entry::Idle?tr(L"Inactive",L"Неактивно"):
                    e.customRequired(cfg)?tr(L"Custom",L"Свой профиль"):
                    e.meta().timing==Entry::Boot?tr(L"Restart",L"Перезапуск"):L"";
                bool linked=status!=Entry::Ready && ui.dependency(id)!=None;
                c.label({641,r.y,linked?181:206,r.h},hint,Small,status==Entry::Conflict?warn:muted,DT_RIGHT);
                if(linked)icon(c,Icon::Arrow,829,r.y+14,accent);
            }
            selector(e,id,r.y+24);
        }
        auto& e=entries[ui.list[current]];
        auto meta=e.meta();
        auto issue=e.issue(cfg);
        auto timing=issue.status==Entry::Idle && meta.timing==Entry::Live?tr(L"Inactive",L"Неактивно"):
            meta.timing==Entry::Boot?tr(L"Restart the game",L"Нужен перезапуск игры"):
            meta.timing==Entry::Install?tr(L"May need restart",L"Возможен перезапуск"):
            e.flags&Session?tr(L"Next session",L"Со следующего входа"):
            e.flags&Preference && !e.toggle && !e.number?tr(L"Confirmation required",L"Нужно подтверждение"):
            tr(L"Live",L"Сразу");
        icon(c,pages[e.page].glyph,246,463,accent);
        c.label({279,457,432,32},e.title.get(),Medium,accent);
        c.label({713,457,214,32},timing,Tag,meta.timing==Entry::Live?muted:warn,DT_RIGHT);
        c.label({246,498,676,49},e.desc.get(),Body,text,DT_LEFT,true);
        auto caution=issue.message;
        if(!caution && e.customRequired(cfg))caution=tr(L"Enabling switches to Custom after confirmation.",
            L"После подтверждения будет выбран свой профиль.");
        wchar_t measured[96]{};
        bool haveCount=!caution && counter(e,measured);
        if(*meta.key)swprintf(info,128,L"[%ls]   %ls",meta.section,meta.key);
        else *info=0;
        bool link=ui.dependency()!=None;
        if(link) {
            c.box(explainBox,fill(Explain,panel),7);
            c.label({731,548,157,31},tr(L"Open   Ctrl + Enter",L"Перейти   Ctrl + Enter"),Tag,accent,DT_RIGHT);
            icon(c,Icon::Arrow,898,554,accent);
        }
        c.label({link?255:246,548,link?463:haveCount?340:680,31},caution?caution:info,Small,
                caution && issue.status!=Entry::Idle?warn:muted);
        if(haveCount)c.label({586,548,340,31},measured,Tag,accent,DT_RIGHT);
    }
    void updatesPage() {
        using A=UpdateAction;
        auto& panelState=ui.update;
        const auto& data=panelState.data;
        auto status=updateStatus(data.phase);
        ReleaseText release(data);
        const bool detail=panelState.offered() || data.phase==Phase::Downloading;
        c.panelBox({242,90,690,90},panel,line);
        c.dot(268,120,5,status.ink);
        c.label({284,103,451,34},status.title.get(),Heading,status.ink);
        releaseLabel(c,{264,137,470,30},release.versions,Body,text);
        if(detail) {
            panelState.wrap(c);
            c.panelBox({242,196,690,185},panel,line);
            c.label({264,204,172,32},tr(L"Release notes",L"Список изменений"),Medium);
            c.label({436,204,252,32},release.metadata,Body,muted);
            if(panelState.more() || panelState.first) {
                wchar_t page[32]{};
                int n=panelState.rows;
                swprintf(page,32,L"%d  /  %d",panelState.first/n+1,(int(panelState.lines.size())+n-1)/n);
                c.label({689,204,120,32},page,Tag,muted,DT_RIGHT);
                iconButton(notesPrev,Back,Icon::Prev,panelState.first>0);
                iconButton(notesNext,Forward,Icon::Next,panelState.more());
            }
            if(panelState.lines.empty())
                c.label({264,249,644,49},tr(L"No release notes provided.",L"Описание релиза отсутствует."),Body,muted);
            for(int i=0;i<panelState.rows;++i) {
                int lineId=panelState.first+i;
                if(lineId>=int(panelState.lines.size()))break;
                c.label({264,244+i*25,646,25},panelState.lines[lineId].c_str(),Body);
            }
            c.label({248,447,680,29},status.description.get(),Small,muted);
        } else {
            c.panelBox({242,196,690,274},panel,line);
            c.box({264,218,46,46},bg,11);
            icon(c,status.ink==good?Icon::Check:status.ink==warn?Icon::Clock:
                   status.ink==error?Icon::Cross:Icon::Download,277,231,status.ink);
            c.label({264,277,646,33},L"GitHub Releases",Heading);
            c.label({264,319,646,74},status.description.get(),Body,text,DT_LEFT,true);
            c.box({264,398,646,1},line);
            c.label({264,410,646,44},data.experimental?
                tr(L"Experimental includes pre-releases. These may be unstable.",
                   L"Экспериментальный канал включает предварительные версии. Возможны сбои."):
                tr(L"Stable releases only. Alpha, beta and RC builds are excluded.",
                   L"Только стабильные версии. Сборки Alpha, Beta и RC пропускаются."),Body,muted);
        }
        for(int i=0;i<panelState.count;++i) {
            auto [action,r]=panelState.buttons[i];
            if(action==A::ToggleAuto || action==A::ToggleExperimental)continue;
            bool primary=action==A::Download || action==A::AfterExit || (action==A::Check && !detail);
            c.panelBox(r,fill(i,primary?selected:action==A::Check?bg:panel),focused(i)?accent:primary?0x34789E:line,9);
            c.label(r,updateLabel(action),Medium,primary?accent:text,DT_CENTER);
        }
        c.panelBox({242,488,690,96},panel,line);
        c.box({264,536,646,1},line);
        for(auto action:{A::ToggleAuto,A::ToggleExperimental}) {
            int id=panelState.index(action);
            int y=action==A::ToggleAuto?513:559;
            if(id!=None) {
                auto r=panelState.buttons[id].box.inset(2);
                if(focused(id))c.panelBox(r,fill(id,panel),accent,9);
                else c.box(r,fill(id,panel),9);
            }
            c.label({264,y-17,394,34},updateLabel(action),Medium,id!=None?text:muted);
            if(action==A::ToggleAuto) {
                c.box({871,y-11,40,22},data.automatic?(id!=None?accent:muted):0x43516A,11);
                c.dot(data.automatic?900:882,y,8,data.automatic?bg:text);
            } else {
                auto ink=id==None?muted:data.experimental?warn:accent;
                c.label({661,y-17,215,34},data.experimental?tr(L"Experimental",L"Экспериментальный"):
                        tr(L"Stable",L"Стабильный"),Medium,ink,DT_RIGHT);
                if(id!=None)icon(c,Icon::Next,891,y-10,ink);
            }
        }
    }
    void dialog() {
        bool quit=ui.prompt==Prompt::Restart;
        bool custom=ui.prompt==Prompt::Custom;
        c.panelBox({242,201,690,262},panel);
        c.label({278,230,624,42},quit?tr(L"Restart the game?",L"Перезапустить игру?"):
                custom?tr(L"Switch to Custom?",L"Перейти на свой профиль?"):entries[ui.pending].title.get(),Heading);
        if(quit) {
            c.label({278,285,624,81},tr(
                L"Your session will end. The game will close normally, install the update and restart through Steam.",
                L"Сеанс завершится. Игра штатно закроется, а после установки обновления снова запустится через Steam."),
                Body,muted,DT_LEFT,true);
        } else if(custom) {
            c.label({278,279,624,25},entries[ui.pending].title.get(),Medium,accent);
            c.label({278,313,624,62},
                tr(L"This may change graphics or content. Switch profiles to enable this setting?",
                   L"Настройка может изменить графику или контент. Сменить профиль?"),
                Body,muted,DT_LEFT,true);
        } else c.label({278,285,624,81},entries[ui.pending].desc.get(),Body,muted,DT_LEFT,true);
        c.panelBox(noBox,fill(Cancel,bg),!ui.confirm?accent:line,9);
        c.label(noBox,tr(L"Cancel",L"Отмена"),Medium,text,DT_CENTER);
        c.panelBox(yesBox,fill(Accept,selected),ui.confirm?accent:line,9);
        const auto* action=quit?tr(L"Restart",L"Перезапустить"):
            custom?tr(L"Switch and enable",L"Сменить и включить"):
            ui.prompt==Prompt::Hotkeys?tr(L"Disable F11",L"Отключить F11"):
            ui.prompt==Prompt::Export?tr(L"Export",L"Экспортировать"):
            ui.prompt==Prompt::Import?tr(L"Import",L"Импортировать"):tr(L"Restore defaults",L"Сбросить");
        c.label(yesBox,action,Medium,accent,DT_CENTER);
    }
    void footer() {
        c.box({242,597,690,1},line);
        const wchar_t* label=ui.prompt!=Prompt::No ? tr(L"Tab   Select      Enter   Activate      Esc   Cancel",
            L"Tab   Выбор      Enter   Нажать      Esc   Отмена"):
            tr(L"Tab   Section     Enter   Select     Esc   Back     F11   Close",
               L"Tab   Раздел     Enter   Выбор     Esc   Назад     F11   Закрыть");
        if(ui.page==Overview && !restart && cfg.enable_hotkeys)
            label=tr(L"Tab   Section      Enter   Select      Alt + F11   Profiler      F11   Close",
                     L"Tab   Раздел      Enter   Выбор      Alt + F11   Профилировщик      F11   Закрыть");
        if(!ui.general() && ui.prompt==Prompt::No) {
            label=tr(L"Tab   Section     Enter   Select     PgUp / PgDn   Page     Esc   Back",
                     L"Tab   Раздел     Enter   Выбор     PgUp / PgDn   Страница     Esc   Назад");
            if(ui.count && slider(entries[ui.list[ui.cursor]]))
                label=tr(L"Left / Right   Adjust     Shift   Large steps     Enter   Type value",
                         L"Стрелки   Изменить     Shift   Крупный шаг     Enter   Ввести число");
            if(ui.entering)
                label=ui.invalid?tr(L"Value out of range. Enter a valid number or press Esc.",
                                    L"Значение вне диапазона. Введите число или нажмите Esc."):
                    tr(L"Type a number     Enter   Save     Esc   Cancel",
                       L"Введите число     Enter   Сохранить     Esc   Отмена");
        }
        if(ui.page==Updates && ui.prompt==Prompt::No && (ui.update.more() || ui.update.first))
            label=tr(L"Arrows   Select     Enter   Activate     PgUp / PgDn   Notes",
                     L"Стрелки   Выбор     Enter   Нажать     PgUp / PgDn   Описание");
        if(!cfg.enable_hotkeys && !ui.entering && ui.prompt==Prompt::No)
            label=tr(L"F11 is off. To reopen, enable F11 shortcuts in Preferences.",
                     L"Чтобы открыть меню снова, включите F11 в настройках.");
        bool note=ui.notice!=Notice::No && ui.now<ui.deadline;
        if(note)label=noticeText[int(ui.notice)].get();
        auto color=note?(ui.notice>=Notice::FailedSave?error:good):ui.entering&&ui.invalid?error:!cfg.enable_hotkeys?warn:muted;
        c.label({242,602,restart?484:682,41},label,Small,color);
        if(restart) {
            icon(c,Icon::Undo,743,612,warn);
            c.label({770,602,160,41},tr(L"Restart required",L"Нужен перезапуск"),Tag,warn);
        }
    }
    void paint() {
        header();
        if(ui.prompt!=Prompt::No) dialog();
        else if(ui.page==Overview) overview();
        else if(ui.page==Profiles) presets();
        else if(ui.page==Updates) updatesPage();
        else options();
        footer();
        GdiFlush();
    }
};
} // namespace ui
