#pragma once
#include "ui_catalog.h"
#include "updates.h"
#include <vector>

namespace ui {
using UpdateAction=updates::Action;
using Phase=updates::Phase;

inline constexpr Rect notesPrev{822,204,39,32}, notesNext{871,204,39,32};
inline constexpr int toastWidth=400, toastHeight=158;
inline Layout toastFit(int w,int h,float scale) {
    int tw=int(toastWidth*scale+.5f), th=int(toastHeight*scale+.5f);
    int margin=int(24*scale);
    return {w-margin-tw,margin,tw,th,scale};
}

struct UpdatePanel {
    updates::View data;
    uint64_t revision=UINT64_MAX;
    struct Button { UpdateAction action; Rect box; };
    Button buttons[6]{};
    int count=0;
    static constexpr int rows=5;
    int first=0;
    float scale=0;
    std::vector<std::wstring> lines;

    bool offered() const {return data.phase==Phase::Available || data.phase==Phase::Ready;}
    bool locked() const {
        return data.phase==Phase::Ready || data.phase==Phase::Downloading ||
               data.phase==Phase::Checking || data.phase==Phase::Scheduled ||
               data.phase==Phase::Unmanaged || data.phase==Phase::Recovering;
    }
    bool sync() {
        auto current=updates::revision();
        if(current==revision)return false;
        revision=current;
        auto next=updates::view();
        if(std::strcmp(next.notes,data.notes) || std::strcmp(next.version,data.version) ||
           (next.phase!=Phase::Available && next.phase!=Phase::Ready && next.phase!=Phase::Downloading)) {
            scale=0;first=0;lines.clear();
        }
        data=next;
        count=0;
        using A=UpdateAction;
        if(!locked())buttons[count++]={A::Check,{745,113,166,44}};
        if(offered()) {
            bool ready=data.phase==Phase::Ready;
            buttons[count++]={ready?A::AfterExit:A::Download,{242,395,206,45}};
            buttons[count++]={ready?A::Restart:A::Later,{460,395,204,45}};
            buttons[count++]={ready?A::Cancel:A::Skip,{676,395,256,45}};
        }
        if(!locked()) {
            buttons[count++]={A::ToggleAuto,{244,490,686,46}};
            buttons[count++]={A::ToggleExperimental,{244,536,686,46}};
        }
        return true;
    }
    int index(UpdateAction action) const {
        for(int i=0;i<count;++i)if(buttons[i].action==action)return i;
        return -1;
    }
    bool more() const {return first+rows<int(lines.size());}
    bool step(int dir) {
        if((dir<0 && first==0) || (dir>0 && !more()))return false;
        first+=rows*dir;
        return true;
    }

    // Reflow only on a different release or DPI. Bound each GDI call even
    // for an unbroken URL, preserve paragraph breaks and UTF-16 pairs.
    void wrap(Canvas& c) {
        if(scale==c.s)return;
        scale=c.s;lines.clear();first=0;
        wchar_t notes[sizeof(data.notes)]{};
        MultiByteToWideChar(CP_UTF8,0,data.notes,-1,notes,int(std::size(notes)));
        auto old=SelectObject(c.dc,c.fonts[Body]);
        auto* start=notes;
        while(*start) {
            auto* end=start;
            while(*end && *end!=L'\n' && *end!=L'\r') {
                if(*end<L' ')*end=L' ';
                ++end;
            }
            if(start==end)lines.emplace_back();
            while(start<end) {
                int fit=0;
                SIZE size{};
                int length=std::min(256,int(end-start));
                GetTextExtentExPointW(c.dc,start,length,c.p(640),&fit,nullptr,&size);
                fit=std::clamp(fit,1,length);
                if(start+fit<end) {
                    int word=fit;
                    while(word && start[word]!=L' ')--word;
                    if(word)fit=word;
                    if(IS_HIGH_SURROGATE(start[fit-1]) && IS_LOW_SURROGATE(start[fit]))
                        fit+=fit==1?1:-1;
                }
                lines.emplace_back(start,fit);
                start+=fit;
                while(start<end && *start==L' ')++start;
            }
            if(*start==L'\r')++start;
            if(*start==L'\n')++start;
        }
        SelectObject(c.dc,old);
    }
};

struct UpdateStatus {
    Label title, description;
    uint32_t ink=accent;
};
inline UpdateStatus updateStatus(Phase phase) {
    switch(phase) {
    case Phase::Checking:
        return {{L"Checking GitHub Releases…",L"Проверяем GitHub Releases…"},
                {L"You can close this menu while we check.",L"Можно закрыть меню, пока идёт проверка."}};
    case Phase::Current:
        return {{L"You're up to date",L"Установлена актуальная версия"},
                {L"No newer release on this channel.",L"В этом канале пока нет более новой версии."},good};
    case Phase::Available:
        return {{L"Update available",L"Доступно обновление"},
                {L"Download first, then choose when to install. Reminders are snoozed for 24 hours.",
                 L"После загрузки вы выберете время установки. Напоминание можно отложить на сутки."}};
    case Phase::Downloading:
        return {{L"Preparing update…",L"Подготовка обновления…"},
                {L"The package is downloaded and verified in the background. You can close this menu.",
                 L"Загрузка и проверка пакета идут в фоне. Меню можно закрыть."}};
    case Phase::Ready:
        return {{L"Ready to install",L"Готово к установке"},
                {L"Restart closes the game normally and reopens it through Steam.",
                 L"При перезапуске игра штатно закроется и снова запустится через Steam."},good};
    case Phase::Scheduled:
        return {{L"Installation scheduled",L"Установка запланирована"},
                {L"The update will install after the game exits.",L"Обновление установится после выхода из игры."},good};
    case Phase::Later:
        return {{L"Reminder snoozed",L"Напоминание отложено"},
                {L"Automatic reminders are paused for 24 hours. Check manually to see the offer now.",
                 L"Напоминание отложено на сутки. Для просмотра обновления нажмите «Проверить»."}};
    case Phase::Skipped:
        return {{L"Version skipped",L"Версия пропущена"},
                {L"Automatic checks will skip this version. Check manually to see it again.",
                 L"Автопроверка пропустит эту версию. Чтобы увидеть её снова, нажмите «Проверить»."}};
    case Phase::Offline:
        return {{L"GitHub unavailable",L"GitHub недоступен"},
                {L"Check your connection and try again.",L"Проверьте подключение и повторите попытку."},warn};
    case Phase::Limited:
        return {{L"GitHub rate limit reached",L"Достигнут лимит запросов GitHub"},
                {L"Please check again later.",L"Повторите проверку позже."},warn};
    case Phase::Invalid:
        return {{L"Verification failed",L"Проверка не пройдена"},
                {L"The release could not be verified. Installation is blocked.",
                 L"Не удалось подтвердить подлинность релиза. Установка заблокирована."},error};
    case Phase::Failed:
        return {{L"Update failed",L"Ошибка обновления"},
                {L"Check the update log for details, then try again.",
                 L"Посмотрите журнал обновления и повторите попытку."},error};
    case Phase::Unmanaged:
        return {{L"Manual installation required",L"Нужна ручная установка"},
                {L"This installation cannot be updated automatically. Get the full package from GitHub Releases.",
                 L"Эту установку нельзя обновить автоматически. Скачайте полный пакет из GitHub Releases."},warn};
    case Phase::Reverted:
        return {{L"Previous version restored",L"Возвращена прежняя версия"},
                {L"Installation was rolled back. See the update log for details.",
                 L"Изменения отменены. Подробности в журнале обновления."},warn};
    case Phase::Recovering:
        return {{L"Rollback scheduled",L"Восстановление запланировано"},
                {L"We'll restore the previous version after you exit the game.",
                 L"Восстановим предыдущую версию после выхода из игры."},warn};
    case Phase::Cancelled:
        return {{L"Update cancelled",L"Обновление отменено"},
                {L"To see available updates again, select Check now.",
                 L"Чтобы снова увидеть доступные обновления, нажмите «Проверить»."}};
    case Phase::Installed:
        return {{L"Update installed",L"Обновление установлено"},
                {L"GMod Turbo started successfully after the update.",L"GMod Turbo успешно запущен после обновления."},good};
    default:
        return {{L"Check for updates",L"Проверка обновлений"},
                {L"Look for a new release on GitHub. You decide when to download and install it.",
                 L"Проверьте наличие новых версий на GitHub. Вы сами решаете, когда загружать и устанавливать обновления."}};
    }
}

inline const wchar_t* updateLabel(UpdateAction action) {
    switch(action) {
    case UpdateAction::Check:return tr(L"Check now",L"Проверить");
    case UpdateAction::Download:return tr(L"Update now",L"Обновить сейчас");
    case UpdateAction::Later:return tr(L"Remind me later",L"Напомнить позже");
    case UpdateAction::Skip:return tr(L"Skip this version",L"Пропустить эту версию");
    case UpdateAction::AfterExit:return tr(L"Install on exit",L"Установить при выходе");
    case UpdateAction::Restart:return tr(L"Restart game",L"Перезапустить игру");
    case UpdateAction::Cancel:return tr(L"Cancel update",L"Отменить обновление");
    case UpdateAction::ToggleAuto:return tr(L"Check automatically at launch",L"Проверять при запуске игры");
    case UpdateAction::ToggleExperimental:return tr(L"Update channel",L"Канал обновлений");
    }
    return L"";
}

struct ReleaseText {
    wchar_t versions[256]{}, metadata[96]{};
    explicit ReleaseText(const updates::View& v) {
        bool target=*v.version && std::strcmp(v.version,v.current) &&
            (v.phase==Phase::Available || v.phase==Phase::Ready || v.phase==Phase::Downloading ||
             v.phase==Phase::Scheduled || v.phase==Phase::Later || v.phase==Phase::Skipped);
        swprintf(versions,std::size(versions),target?L"%hs   →   %hs":tr(L"Installed   %hs",L"Установлено   %hs"),
                 v.current,v.version);
        wchar_t amount[48]{};
        if(v.size) {
            bool mb=v.size>=1000000;
            if(v.size<1000)swprintf(amount,48,L"%u %ls",unsigned(v.size),tr(L"B",L"Б"));
            else swprintf(amount,48,L"%.2f %ls",double(v.size)/(mb?1000000:1000),
                          mb?tr(L"MB",L"МБ"):tr(L"KB",L"КБ"));
            if(auto p=std::wcschr(amount,L'.');p && g_cfg.ui_russian)*p=L',';
        }
        wchar_t date[24]{};
        if(g_cfg.ui_russian && std::strlen(v.date)==10 && v.date[4]=='-' && v.date[7]=='-')
            swprintf(date,24,L"%.2hs.%.2hs.%.4hs",v.date+8,v.date+5,v.date);
        else swprintf(date,24,L"%hs",v.date);
        swprintf(metadata,std::size(metadata),L"%ls%ls%ls",date,*date && *amount?L"   ·   ":L"",amount);
    }
};

// Dynamic release names can be far longer than a normal SemVer.
inline void releaseLabel(Canvas& c,Rect r,const wchar_t* value,Font font,uint32_t ink) {
    auto old=SelectObject(c.dc,c.fonts[font]);
    SIZE size{}; int fit=0, length=int(std::wcslen(value));
    GetTextExtentExPointW(c.dc,value,length,c.p(r.w-1),&fit,nullptr,&size);
    if(fit<length) {
        GetTextExtentPoint32W(c.dc,L"…",1,&size);
        GetTextExtentExPointW(c.dc,value,length,c.p(r.w-1)-size.cx,&fit,nullptr,&size);
    }
    SelectObject(c.dc,old);
    if(fit>=length)c.label(r,value,font,ink);
    else {
        int n=fit;
        if(n && IS_HIGH_SURROGATE(value[n-1]))--n;
        c.label(r,(std::wstring(value,n)+L"…").c_str(),font,ink);
    }
}

inline void paintToast(Canvas& c,const updates::View& data) {
    bool ready=data.phase==Phase::Ready;
    auto tone=ready?good:accent;
    ReleaseText release(data);
    c.box({0,0,toastWidth,toastHeight},bg);
    c.panelBox({0,0,toastWidth,toastHeight},rail,0x37516B,16);
    mark(c,18,17);
    c.label({71,12,229,30},L"GMod Turbo",Medium);
    c.box({303,14,79,27},selected,7);
    c.label({303,14,79,27},tr(L"F11  View",L"F11  Детали"),Tag,accent,DT_CENTER);
    c.label({18,48,364,29},ready?tr(L"Ready to install",L"Готово к установке"):
            tr(L"Update available",L"Доступно обновление"),Heading,tone);
    releaseLabel(c,{19,77,363,23},release.versions,Body,text);
    c.label({19,100,363,23},release.metadata,Small,muted);
    wchar_t preview[sizeof(data.notes)]{};
    MultiByteToWideChar(CP_UTF8,0,data.notes,-1,preview,int(std::size(preview)));
    auto* first=preview+std::wcsspn(preview,L" \t\r\n#");
    first[std::wcscspn(first,L"\r\n")]=0;
    releaseLabel(c,{19,123,363,23},*first?first:tr(L"View release details",L"Подробнее о релизе"),Small,muted);
    GdiFlush();
}
} // namespace ui
