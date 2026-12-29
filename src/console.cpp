#include "hotkeys.h"
#include "config.h"
#include "console.h"
#include <commctrl.h>
#include "console_text.h"
#include "console_rtf.h"
#include <dwmapi.h>
#include <algorithm>
#include <deque>
#include <mutex>
#include <vector>

namespace console {
namespace {
using namespace detail;
Text read(HWND h) {
    Text s(GetWindowTextLengthW(h)+1,0);
    s.resize(GetWindowTextW(h,s.data(),int(s.size())));
    return s;
}

std::mutex lock;
std::deque<Part> pending;
std::deque<std::string> commands;
size_t pendingUnits=0;
uint64_t pendingLoss=0;
std::atomic<unsigned> choiceGeneration{};
struct CommandName {
    std::string original,folded;
    explicit CommandName(const char* name):original(name) {
        // Most engine keys are already lowercase ASCII. Only materialize
        // an extra search key for mixed case and Unicode names.
        if (std::any_of(original.begin(),original.end(),[](unsigned char c) {
            return (c>='A' && c<='Z') || c>127;
        })) folded=utf8(lower(wide(name)));
    }
    std::string_view key() const {return folded.empty()?original:folded;}
};
std::vector<CommandName> names;
std::vector<unsigned> order;
std::vector<Text> arguments;
Text request,answer;
unsigned revision=0;
std::atomic<bool> ready{},visible{};
std::atomic<bool> queued{};

// IConsoleDisplayFunc has three slots and no virtual destructor.
struct Display {
    void push(const char* msg,COLORREF color=ink,bool local=false) {
        if (!msg || !*msg || !g_cfg.modernConsole) return;
        auto stamp=clockStamp();
        std::string_view bytes(msg);
        bool clipped=bytes.size()>4*limit;
        if (clipped) {
            bytes.remove_prefix(bytes.size()-4*limit);
            while (!bytes.empty() && (bytes.front()&0xc0)==0x80) bytes.remove_prefix(1);
        }
        // UTF-8 needs at most one UTF-16 code unit per input byte.
        Text s(bytes.size(),0);
        s.resize(MultiByteToWideChar(CP_UTF8,0,bytes.data(),int(bytes.size()),s.data(),int(s.size())));
        if (s.size()>limit) {
            size_t cut=s.size()-limit;
            if (IS_LOW_SURROGATE(s[cut])) ++cut;
            s=s.substr(cut);
            clipped=true;
        }
        std::lock_guard guard(lock);
        pendingLoss+=clipped;
        pendingUnits+=s.size();
        pending.push_back({std::move(s),color,stamp,local});
        while (pending.size()>maxPending || pendingUnits>limit) {
            ++pendingLoss;
            pendingUnits-=pending.front().text.size();
            pending.pop_front();
        }
    }
    virtual void colorPrint(const BYTE* rgb,const char* msg) {
        push(msg, rgb && rgb[0]+rgb[1]+rgb[2]>190 ? RGB(rgb[0],rgb[1],rgb[2]) : ink);
    }
    virtual void print(const char* msg) { push(msg); }
    virtual void debug(const char* msg) { push(msg,muted); }
} display;

void* interfaceOf(const char* module,const char* id) {
    auto h=GetModuleHandleA(module);
    if (!h) return nullptr;
    auto create=reinterpret_cast<void*(*)(const char*,int*)>(GetProcAddress(h,"CreateInterface"));
    return create ? create(id,nullptr) : nullptr;
}
void* slot(void* object,int index) { return (*static_cast<void***>(object))[index]; }
struct Entry {
    void** table;
    Entry* next;
    bool registered;
    const char* name;
    const char* help;
    int flags;
};
static_assert(offsetof(Entry,name)==24);
void *engine=nullptr,*vars=nullptr;
using Submit=void(*)(void*,const char*);
Submit submit=nullptr;

bool connect() {
    engine=interfaceOf("engine.dll","VEngineClient013");
    vars=interfaceOf("vstdlib.dll","VEngineCvar004");
    if (!engine || !vars) return false;
    // Only use the verified win64 layout. On mismatch the original key stays native.
    if (!slot(engine,106) || !slot(vars,16) || !slot(vars,21)) return false;
    if (memcmp(slot(engine,106),"\x48\x8b\xca\xe9",4) ||
        memcmp(slot(vars,16),"\x48\x8b\x41\x50\xc3",5) ||
        memcmp(slot(vars,21),"\x48\x89\x54\x24\x10\x53",6)) return false;
    submit=reinterpret_cast<Submit>(slot(engine,106));
    reinterpret_cast<void(*)(void*,Display*)>(slot(vars,21))(vars,&display);
    TurboLog("%s",tr("Turbo console: attached engine display and command buffer","Консоль Turbo: подключены вывод и буфер команд движка"));
    return true;
}
void indexCommands() {
    auto first=reinterpret_cast<Entry*(*)(void*)>(slot(vars,16));
    // Keep owned names, never pointers into add-ons that can unload between cycles.
    std::vector<CommandName> list;
    unsigned n=0;
    int count=0;
    for (auto p=first(vars); p && ++count<65536; p=p->next) {
        if (!p->name || !*p->name || (p->flags & (2|16))) continue;
        if (list.empty() && n<names.size() && names[n].original==p->name) {++n;continue;}
        if (list.empty()) {
            list.reserve(std::max<size_t>(4096,names.size()+64));
            list.insert(list.end(),names.begin(),names.begin()+n);
        }
        list.emplace_back(p->name);
        ++n;
    }
    if (list.empty()) {
        if (n==names.size()) return;
        list.insert(list.end(),names.begin(),names.begin()+n);
    }
    std::vector<unsigned> sorted(n);
    for (unsigned i=0;i<n;++i) sorted[i]=i;
    std::sort(sorted.begin(),sorted.end(),[&](unsigned a,unsigned b){return list[a].key()<list[b].key();});
    std::lock_guard guard(lock);
    names.swap(list);
    order.swap(sorted);
    ++choiceGeneration;
}
bool queue(const Text& t) {
    std::lock_guard guard(lock);
    if (commands.size()>=128) return false;
    commands.push_back(utf8(t)+"\n");
    queued=true;
    return true;
}
} // namespace

void cycle(void* lua,bool client,Complete complete) {
    static ULONGLONG retry=0, lastIndex=0;
    const auto now=GetTickCount64();
    if (!ready) {
        if (now<retry) return;
        retry=now+5000;
        if (!connect()) {
            TurboLog("%s",tr("Turbo console unavailable, using native key",
                "Консоль Turbo недоступна, клавиша открывает стандартную консоль"));
            return;
        }
        ready=true;
    }
    if (!visible && !queued) { lastIndex=0; return; }
    if (!visible) lastIndex=0;
    if (visible && (!lastIndex || now-lastIndex>2500)) { lastIndex=now; indexCommands(); }
    static unsigned done[2]{};
    Text q;
    unsigned rev;
    std::deque<std::string> batch;
    {
        std::lock_guard guard(lock);
        batch.swap(commands);
        queued=false;
        rev=revision;
        if (visible && rev!=done[client]) { done[client]=rev; q=request; }
    }
    for (auto& command: batch) submit(engine,command.c_str());
    if (q.empty() || !complete) return;
    auto values=wide(complete(lua,utf8(q).c_str()).c_str());
    if (values.empty()) return;
    std::lock_guard guard(lock);
    if (rev!=revision) return;
    ++choiceGeneration;
    answer=q;
    for (size_t i=0;i<values.size() && arguments.size()<32;) {
        auto j=values.find(L'\n',i);
        auto v=values.substr(i,j-i);
        if (!v.empty() && v.size()<1024 && v.find_first_of(L"\r\n")==Text::npos &&
            std::find(arguments.begin(),arguments.end(),v)==arguments.end()) arguments.push_back(v);
        if (j==Text::npos) break;
        i=j+1;
    }
}

namespace {
HWND window,logBox,input,search,suggest,buttons[ActionCount];
std::atomic<HWND> game{};
HFONT normal,mono,title,small;
HBRUSH field,background;
std::atomic<WNDPROC> previous{};
int filter=All, hover=-1, dpi=96, zoom=100;
Text term,draft,notice;
COLORREF noticeColor;
ULONGLONG noticeUntil=0;
std::deque<Text> history;
size_t pos=0;
Buffer buffer;
Projection projection;
std::vector<Text> choices;
bool changing=false, dismissed=false, grouped=true, following=true, russian=false;
unsigned seenChoiceGeneration=0;
int px(int logical) {return MulDiv(logical,dpi,96);}
int logical(int pixels) {return MulDiv(pixels,96,dpi);}
void scaleLog() {
    // WM_SETFONT erases RichEdit run colors. Zoom retains all run formatting
    // and the current selection when moving between monitors.
    if (!logBox) return;
    auto dc=GetDC(logBox);
    int baseDpi=dc?GetDeviceCaps(dc,LOGPIXELSY):96;
    if (dc) ReleaseDC(logBox,dc);
    SendMessageW(logBox,EM_SETZOOM,dpi*zoom,100*baseDpi);
}
void refreshFooter() {
    RECT r{};
    GetClientRect(window,&r);
    r.top=r.bottom-px(30);
    InvalidateRect(window,&r,TRUE);
}
void feedback(Text msg,COLORREF color=good) {
    notice=std::move(msg);
    noticeUntil=GetTickCount64()+5000;
    noticeColor=color;
    refreshFooter();
}
void updateStatus() {
    RECT r{};
    GetClientRect(window,&r);
    r.top=r.bottom-px(125);
    r.bottom-=px(80);
    InvalidateRect(window,&r,TRUE);
    InvalidateRect(buttons[Live],nullptr,FALSE);
}
// Append small live deltas only if both ends of the previous page still
// agree with the raw records. A changing tail or repeat counter gets a
// complete page refresh. Two pages is the hard cap even under a slow trickle.
size_t drawnChars=0,drawnRepeat=0;
size_t appendStart() {
    auto& p=projection;
    const auto& rows=p.rows;
    size_t drawn=p.last-p.first;
    if (!drawn || rows.size()<drawn) return 0;
    auto it=std::lower_bound(rows.begin(),rows.end(),p.high,
        [](const Row& row,Anchor key){return projection.anchor(buffer,row)<key;});
    if (it==rows.end() || p.anchor(buffer,*it)!=p.high || it->count!=drawnRepeat) return 0;
    size_t start=size_t(it-rows.begin())+1;
    if (start<drawn || p.anchor(buffer,rows[start-drawn])!=p.low) return 0;
    if (rows.size()-start>8 || rows.size()-start+drawn>Projection::pageRows*2) return 0;
    size_t n=drawnChars;
    for (size_t i=start;i<rows.size();++i) n+=rows[i].length;
    if (n>Projection::pageChars) return 0;
    p.first=start-drawn;
    p.last=rows.size();
    p.high=p.anchor(buffer,rows.back());
    return start;
}
void page(Projection::Jump jump=Projection::Latest,bool incremental=false) {
    if (projection.rows.empty() || (jump==Projection::Earlier && following && !projection.first) ||
        (jump==Projection::Later && projection.high>=projection.anchor(buffer,projection.rows.back())))
        jump=Projection::Latest;
    size_t start=incremental?appendStart():0;
    if (!start) {
        projection.page(buffer,jump);
        drawnChars=0;
    } else if (start==projection.last) {updateStatus();return;}
    following=jump==Projection::Latest;
    RichPage rtf;
    for (size_t i=start?start:projection.first;i<projection.last;++i) {
        if (i!=projection.first) rtf.body+="\\par ";
        const auto& row=projection.rows[i];
        drawnChars+=row.length;
        drawnRepeat=row.count;
        rtf.row(buffer.at(row.line),row);
    }
    if (!start) SendMessageW(logBox,WM_SETREDRAW,FALSE,0);
    rtf.apply(logBox,24,start!=0);
    if (!start) SendMessageW(logBox,WM_SETREDRAW,TRUE,0);
    if (following) {
        SendMessageW(logBox,EM_SETSEL,-1,-1);
        SendMessageW(logBox,EM_SCROLLCARET,0,0);
    }
    SendMessageW(logBox,WM_VSCROLL,following?SB_BOTTOM:SB_TOP,0);
    if (!start) InvalidateRect(logBox,nullptr,FALSE);
    updateStatus();
}
bool reading() {
    if (!projection.last) return false;
    CHARRANGE selection{};
    SendMessageW(logBox,EM_EXGETSEL,0,LPARAM(&selection));
    SCROLLINFO si{};
    si.cbSize=sizeof(si);
    si.fMask=SIF_ALL;
    if (selection.cpMin!=selection.cpMax) return true;
    return IsWindowVisible(logBox) && GetScrollInfo(logBox,SB_VERT,&si) && si.nPage &&
           si.nPos+int(si.nPage)<si.nMax-2;
}
void flush(bool reset=false) {
    std::deque<Part> parts;
    uint64_t lost=0;
    size_t incoming=0;
    {
        std::lock_guard guard(lock);
        if (!reset && pending.empty()) return;
        parts.swap(pending);
        incoming=std::exchange(pendingUnits,0);
        lost=std::exchange(pendingLoss,0);
    }
    bool incremental=!reset && !buffer.tail.time;
    // Never splice independent messages together across an ingress gap.
    if (lost && !buffer.tail.text.empty()) buffer.commit();
    buffer.lostPieces+=lost;
    buffer.append(parts,incoming);
    projection.rebuild(buffer,filter,term,grouped);
    // Preserve the exact selection, including across eviction. Ctrl+End
    // reattaches a frozen page to the live end of the journal.
    if (!reset && (!following || reading())) {
        following=false;
        updateStatus();
        return;
    }
    page(Projection::Latest,incremental);
}
void setFilter(int value) {
    filter=value;
    for (int id:{ShowAll,ShowErrors,ShowWarnings,ShowLua,ShowTurbo}) InvalidateRect(buttons[id],nullptr,FALSE);
    flush(true);
}
void resetView() {
    term.clear();
    if (GetWindowTextLengthW(search)) SetWindowTextW(search,L"");
    setFilter(All);
}
void clear() {
    {
        std::lock_guard guard(lock);
        pending.clear();
        pendingUnits=pendingLoss=0;
    }
    buffer={};
    resetView();
    queue(L"clear");
}

// Copy without a selection works across virtual pages. Export deliberately
// ignores the current category, search and display grouping.
Text plainLog(bool filtered) {
    Text out;
    out.reserve(buffer.units+16*buffer.size());
    if (!filtered && (buffer.expired || buffer.lostPieces)) {
        out+=tr(L"[Turbo] Expired lines: ",L"[Turbo] Вытеснено строк: ")+std::to_wstring(buffer.expired);
        out+=tr(L", lost fragments: ",L", потеряно фрагментов: ")+std::to_wstring(buffer.lostPieces)+L"\r\n";
    }
    for (size_t i=0;i<buffer.size();++i) {
        const auto& line=buffer.at(i);
        if (filtered && !line.matches(filter,term)) continue;
        out+=clockText(line.time);
        out+=L"  ";
        out+=line.text;
        out+=L"\r\n";
    }
    return out;
}
bool clipboard(Span text) {
    if (text.empty()) return false;
    auto memory=GlobalAlloc(GMEM_MOVEABLE,(text.size()+1)*sizeof(wchar_t));
    if (!memory) return false;
    auto dst=static_cast<wchar_t*>(GlobalLock(memory));
    if (!dst) { GlobalFree(memory);return false; }
    memcpy(dst,text.data(),text.size()*sizeof(wchar_t));
    dst[text.size()]=0;
    GlobalUnlock(memory);
    bool ok=false;
    if (OpenClipboard(window)) {
        ok=EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,memory);
        CloseClipboard();
    }
    if (!ok) GlobalFree(memory);
    return ok;
}
void copyLog() {
    CHARRANGE sel{};
    SendMessageW(logBox,EM_EXGETSEL,0,LPARAM(&sel));
    if (sel.cpMin!=sel.cpMax) { SendMessageW(logBox,WM_COPY,0,0); return; }
    if (!projection.hits) {feedback(tr(L"No matching messages",L"Нет подходящих сообщений"),warn);return;}
    if (clipboard(plainLog(true))) feedback(tr(L"Matching messages copied",L"Найденные сообщения скопированы"));
    else feedback(tr(L"Clipboard unavailable",L"Буфер обмена недоступен"),error);
}
bool exportLog(const Text& path) {
    auto data=utf8(plainLog(false));
    if (data.empty()) return false;
    HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    DWORD written=0;
    bool ok=WriteFile(file,data.data(),DWORD(data.size()),&written,nullptr) && written==data.size();
    return CloseHandle(file) && ok;
}
void saveLog() {
    flush();
    if (!buffer.size()) {feedback(tr(L"Log is empty",L"Журнал пуст"),warn);return;}
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t name[96]{};
    swprintf(name,std::size(name),L"turbo-console-%04u%02u%02u-%02u%02u%02u-%03u.log",
        now.wYear,now.wMonth,now.wDay,now.wHour,now.wMinute,now.wSecond,now.wMilliseconds);
    if (*g_moduleDir && exportLog(Text(g_moduleDir)+L"\\"+name))
        feedback(tr(L"Saved next to the Turbo DLL: ",L"Сохранено рядом с DLL Turbo: ")+Text(name));
    else feedback(tr(L"Could not save the log in the Turbo folder",L"Не удалось сохранить журнал в папке Turbo"),error);
}
void diagnostics(bool help) {
    auto row=[](Text s) {display.push(utf8(L"[Turbo] "+s+L"\n").c_str(),mint,true);};
    if (help) {
        for (const auto& cmd:localCommands) row(Text(cmd.name)+L"    "+cmd.help.get());
        row(tr(L"Ctrl+1…5   Filters     Ctrl+F   Search     Ctrl+G   Group repeats",
               L"Ctrl+1…5   Категории     Ctrl+F   Поиск     Ctrl+G   Свернуть повторы"));
        row(tr(L"Ctrl+PgUp / PgDn   Pages     Ctrl+Home / End   First / latest",
               L"Ctrl+PgUp / PgDn   Страницы     Ctrl+Home / End   Начало / конец"));
        row(tr(L"Ctrl+S   Save log     Ctrl+L   Clear     Ctrl+\x60   Native console",
               L"Ctrl+S   Сохранить     Ctrl+L   Очистить     Ctrl+Ё   Стандартная консоль"));
        row(tr(L"Ctrl+↑ / ↓   History     Tab   Complete     Ctrl+± / 0   Zoom / reset",
               L"Ctrl+↑ / ↓   История     Tab   Подсказка     Ctrl+± / 0   Масштаб / сброс"));
        return;
    }
    auto count=[](const auto& a){return std::to_wstring(a.load(std::memory_order_relaxed));};
    auto state=[](bool b){return b?tr(L"on",L"вкл."):tr(L"off",L"выкл.");};
    row(Text(g_stats.dxvk_active.load()?L"DXVK":L"Direct3D 9")+
        tr(L"    Frames: ",L"    Кадров: ")+count(g_stats.frames)+
        tr(L"    Draw calls: ",L"    Вызовов отрисовки: ")+count(g_stats.draw_calls));
    auto fps=[](double n){return n>0?std::to_wstring(uint64_t(n+.5)):Text(L"—");};
    row(Text(tr(L"Average FPS: ",L"Средний FPS: "))+fps(g_stats.last_avg_fps.load())+
        L"    1% Low: "+fps(g_stats.last_low1_fps.load()));
    row(Text(L"LuaJIT    ")+tr(L"Patched states: ",L"Настроено состояний: ")+count(g_stats.luajit_states_patched)+
        tr(L"    GC steps: ",L"    Шагов GC: ")+count(g_stats.luajit_gc_steps));
    row(Text(tr(L"File cache setting: ",L"Кеш файлов в настройках: "))+state(g_cfg.enable_filesystem_cache)+
        tr(L"    Negative hits: ",L"    Пропущено повторных поисков: ")+count(g_stats.fs_neg_cache_hits));
    row(Text(tr(L"Workshop setting: ",L"Workshop в настройках: "))+state(g_cfg.enable_workshop_turbo)+
        tr(L"    Extracted: ",L"    Распаковано: ")+count(g_stats.workshop_extracted));
    row(Text(tr(L"Log lines: ",L"Строк в журнале: "))+std::to_wstring(buffer.size())+
        tr(L"    Errors: ",L"    Ошибок: ")+std::to_wstring(buffer.errorCount())+
        tr(L"    Warnings: ",L"    Предупреждений: ")+std::to_wstring(buffer.warningCount()));
    row(Text(tr(L"Expired lines: ",L"Вытеснено строк: "))+std::to_wstring(buffer.expired)+
        tr(L"    Lost fragments: ",L"    Потеряно фрагментов: ")+std::to_wstring(buffer.lostPieces));
}
void fitLog(int reserved) {
    RECT r{};
    GetClientRect(window,&r);
    MoveWindow(logBox,px(21),px(110),r.right-px(42),std::max(1,int(r.bottom)-px(233)-reserved),TRUE);
    if (following && projection.last) SendMessageW(logBox,WM_VSCROLL,SB_BOTTOM,0);
}
void hideChoices() {
    dismissed=true;
    refreshFooter();
    if (choices.empty()) return;
    choices.clear();
    ShowWindow(suggest,SW_HIDE);
    fitLog(0);
}
void fill(const Text& t) {
    {
        std::lock_guard guard(lock);
        arguments.clear();
        answer.clear();
        request.clear();
        ++revision;
    }
    changing=true;
    SetWindowTextW(input,t.c_str());
    SendMessageW(input,EM_SETSEL,-1,-1);
    changing=false;
    hideChoices();
    SetFocus(input);
}
void accept() {
    int index=int(SendMessageW(suggest,LB_GETCURSEL,0,0));
    if (index>=0 && index<int(choices.size())) fill(choices[index]+L" ");
}
void updateChoices(bool changed) {
    const auto generation=choiceGeneration.load();
    if (!changed && seenChoiceGeneration==generation) return;
    seenChoiceGeneration=generation;
    if (changed) dismissed=false;
    Text t=read(input), q=lower(t);
    std::vector<Text> found;
    {
        std::lock_guard guard(lock);
        auto sep=q.find(L' ');
        if (changed) {
            arguments.clear();
            answer.clear();
            request=sep==Text::npos || q.starts_with(L"/") || t.size()>1023?L"":t;
            ++revision;
        }
        if (answer==t) found=arguments;
        if (!q.empty() && found.empty()) {
            for (const auto& c:localCommands)
                if (Span(c.name).starts_with(q)) found.emplace_back(c.name);
            Text prefix;
            if (sep!=Text::npos) {
                if (q.substr(0,sep)!=L"help" && q.substr(0,sep)!=L"find" && q.substr(0,sep)!=L"toggle")
                    q.clear();
                prefix=t.substr(0,sep+1);
                if (!q.empty()) q.erase(0,sep+1);
            }
            if (!q.empty()) {
                auto bytes=utf8(q);
                auto it=std::lower_bound(order.begin(),order.end(),bytes,
                    [](unsigned i,const std::string& key){return names[i].key()<key;});
                for (;it!=order.end() && found.size()<7 && names[*it].key().starts_with(bytes);++it)
                    found.push_back(prefix+wide(names[*it].original.c_str()));
            }
        }

    }
    if (choices==found) return;
    choices=std::move(found);
    refreshFooter();
    SendMessageW(suggest,LB_RESETCONTENT,0,0);
    for (auto& s:choices) SendMessageW(suggest,LB_ADDSTRING,0,LPARAM(s.c_str()));
    SendMessageW(suggest,LB_SETCURSEL,0,0);
    RECT r{};
    GetClientRect(window,&r);
    int h=int(std::min<size_t>(7,choices.size()))*int(SendMessageW(suggest,LB_GETITEMHEIGHT,0,0))+4;
    h=std::min(h,int(r.bottom)-px(237));
    fitLog(choices.empty()?0:h+px(5));
    SetWindowPos(suggest,HWND_TOP,px(18),r.bottom-px(125)-h,r.right-px(36),h,
        SWP_NOACTIVATE|(choices.empty()?SWP_HIDEWINDOW:SWP_SHOWWINDOW));
}
void run() {
    auto cmd=read(input);
    if (utf8(cmd).size()>1023 || cmd.find_first_of(L"\r\n")!=Text::npos) {
        feedback(tr(L"Enter a single command up to 1023 bytes",L"Введите одну команду длиной до 1023 байт"),error);
        return;
    }
    auto end=cmd.find_last_not_of(L" \t");
    if (end==Text::npos) return;
    Text key=lower(cmd.substr(0,end+1));
    bool local=key==L"/help" || key==L"/status" || key==L"/save";
    if (!local && key!=L"clear" && !queue(cmd)) {
        feedback(tr(L"Command queue full",L"Очередь команд заполнена"),error);
        return;
    }
    if (history.empty() || history.back()!=cmd) history.push_back(cmd);
    if (history.size()>500) history.pop_front();
    pos=history.size();
    draft.clear();
    fill(L"");
    if (key==L"clear") {clear();return;}
    if (key==L"/save") {saveLog();return;}
    display.push(utf8(L"› "+cmd+L"\n").c_str(),mint,true);
    if (local) { diagnostics(key==L"/help"); resetView(); }
    else flush();
}
void closeConsole(bool original=false) {
    visible=false;
    KillTimer(window,1);
    ShowWindow(window,SW_HIDE);
    SetForegroundWindow(game);
    SetFocus(game);
    if (original) queue(L"showconsole");
}
bool grave(WPARAM key,LPARAM data) {
    return key==VK_OEM_3 || ((data>>16)&255)==0x29;
}
void label(HDC,RECT,HFONT,COLORREF,const wchar_t*,bool center=false);
void emptyHint(HWND h,HDC dc) {
    if (GetWindowTextLengthW(h)!=0) return;
    RECT r{};
    GetClientRect(h,&r);
    r.left+=px(3);
    if (h==search) label(dc,r,normal,muted,tr(L"Search log",L"Поиск по журналу"));
    if (h==input) label(dc,r,mono,muted,tr(L"Command or /help",L"Команда или /help"));
    if (h==logBox) label(dc,r,normal,muted,buffer.size()?tr(L"No matches. Try another category or search.",
        L"Ничего не найдено. Измените категорию или запрос."):tr(L"Waiting for messages",L"Ожидание сообщений"),true);
}
LRESULT CALLBACK editProc(HWND h,UINT m,WPARAM k,LPARAM l,UINT_PTR,DWORD_PTR) {
    if ((m==WM_PRINTCLIENT || m==WM_PAINT) && h!=suggest) {
        auto result=DefSubclassProc(h,m,k,l);
        auto dc=m==WM_PRINTCLIENT?HDC(k):GetDC(h);
        if (dc) {
            emptyHint(h,dc);
            if (m==WM_PAINT) ReleaseDC(h,dc);
        }
        return result;
    }
    if (m==WM_KEYDOWN) {
        bool ctrl=GetKeyState(VK_CONTROL)<0;
        if (grave(k,l)) { if (!(l&(1<<30))) closeConsole(ctrl); return 0; }
        if (k==VK_ESCAPE) {
            if (!choices.empty()) hideChoices();
            else if (h==search) { SetWindowTextW(search,L""); SetFocus(input); }
            else closeConsole();
            return 0;
        }
        if (ctrl && (k==VK_OEM_PLUS || k==VK_ADD || k==VK_OEM_MINUS || k==VK_SUBTRACT || k=='0')) {
            zoom=k=='0'?100:std::clamp(zoom+((k==VK_OEM_PLUS || k==VK_ADD)?10:-10),60,200);
            scaleLog();
            return 0;
        }
        if (ctrl && k>='1' && k<='5') {setFilter(int(k-'1')); return 0;}
        // One export or grouping toggle per press. Keep navigation and zoom repeatable.
        if (ctrl && (k=='S' || k=='G') && (l&(1<<30))) return 0;
        if (ctrl && k=='S') {saveLog();return 0;}
        if (ctrl && k=='G') {grouped=!grouped;InvalidateRect(buttons[Group],nullptr,FALSE);flush(true);return 0;}
        if (ctrl && k==VK_END) {page();return 0;}
        if (ctrl && k==VK_HOME) {page(Projection::Oldest);return 0;}
        if (ctrl && k==VK_PRIOR) {page(Projection::Earlier);return 0;}
        if (ctrl && k==VK_NEXT) {page(Projection::Later);return 0;}
        if (!ctrl && (k==VK_PRIOR || k==VK_NEXT) && h!=logBox) {
            SendMessageW(logBox,WM_VSCROLL,k==VK_PRIOR?SB_PAGEUP:SB_PAGEDOWN,0);return 0;
        }
        if (ctrl && k=='F') { SetFocus(search); SendMessageW(search,EM_SETSEL,0,-1); return 0; }
        if (ctrl && k=='L') { clear(); return 0; }
        if (ctrl && k=='A') { SendMessageW(h,EM_SETSEL,0,-1); return 0; }
        if (ctrl && k=='V' && h!=logBox) { SendMessageW(h,WM_PASTE,0,0); return 0; }
        if (ctrl && k=='X' && h!=logBox) { SendMessageW(h,WM_CUT,0,0); return 0; }
        if (ctrl && k=='C') { SendMessageW(h,WM_COPY,0,0); return 0; }
        if (k==VK_RETURN) {
            if (h==input) run();
            else if (h==suggest) accept();
            else SetFocus(input);
            return 0;
        }
        if (k==VK_TAB) {
            if (h==input && !choices.empty()) accept();
            else SetFocus(h==input?search:input);
            return 0;
        }
        if (h==input && (k==VK_UP || k==VK_DOWN)) {
            if (!ctrl && !choices.empty()) {
                int i=int(SendMessageW(suggest,LB_GETCURSEL,0,0)), n=int(choices.size());
                SendMessageW(suggest,LB_SETCURSEL,(i+n+(k==VK_UP?-1:1))%n,0);
                refreshFooter();
            } else {
                if (pos==history.size()) draft=read(input);
                if (k==VK_UP && pos) --pos;
                if (k==VK_DOWN && pos<history.size()) ++pos;
                fill(pos<history.size()?history[pos]:draft);
            }
            return 0;
        }
    }
    if (m==WM_CHAR && (k==1 || k==3 || k==6 || k==7 || k==19 || k==12 || k==13 || k==9 || k==22 || k==24 || k==27 || grave(0,l))) return 0;
    if (window && (m==WM_SETFOCUS || m==WM_KILLFOCUS)) InvalidateRect(window,nullptr,FALSE);
    if (m==WM_SETFOCUS && h==input && !changing && read(input).empty()) dismissed=false;
    if (m==WM_SETFOCUS && h!=input && h!=suggest) hideChoices();
    return DefSubclassProc(h,m,k,l);
}

bool compact=false;
constexpr int minWidth=680,minHeight=424;
void layout(int w,int h) {
    if (!input || !buttons[Live]) return;
    w=logical(w); h=logical(h);
    compact=w<850;
    auto place=[](HWND target,int x,int y,int width,int height) {
        MoveWindow(target,px(x),px(y),px(width),px(height),TRUE);
    };
    int x=18;
    auto action=[&](int id,int width) {
        place(buttons[id],x,64,width,31);
        x+=width+5;
    };
    action(ShowAll,compact?45:55);
    action(ShowErrors,compact?79:89);
    action(ShowWarnings,compact?89:145);
    action(ShowLua,compact?44:54);
    action(ShowTurbo,compact?60:73);
    x=w-18-(compact?258:365);
    action(Group,compact?42:85);
    action(Copy,compact?72:104);
    action(Save,compact?57:84);
    action(Clear,compact?72:77);
    place(search,w-273,22,178,22);
    fitLog(0);
    place(buttons[Older],w-187,h-115,34,29);
    place(buttons[Newer],w-148,h-115,34,29);
    place(buttons[Live],w-109,h-115,91,29);
    place(input,49,h-61,w-207,25);
    place(buttons[Run],w-138,h-71,120,41);
    if (!choices.empty()) hideChoices();
    InvalidateRect(window,nullptr,TRUE);
}
void box(HDC dc,RECT r,COLORREF c,int radius=8) {
    if (!radius) {
        SetDCBrushColor(dc,c);
        FillRect(dc,&r,HBRUSH(GetStockObject(DC_BRUSH)));
        return;
    }
    auto old=SelectObject(dc,GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc,c);
    auto pen=SelectObject(dc,GetStockObject(NULL_PEN));
    RoundRect(dc,r.left,r.top,r.right,r.bottom,px(radius),px(radius));
    SelectObject(dc,pen);
    SelectObject(dc,old);
}
void label(HDC dc,RECT r,HFONT f,COLORREF c,const wchar_t* value,bool center) {
    auto old=SelectObject(dc,f);
    SetBkMode(dc,TRANSPARENT);
    SetTextColor(dc,c);
    DrawTextW(dc,value,-1,&r,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX|DT_END_ELLIPSIS|(center?DT_CENTER:DT_LEFT));
    SelectObject(dc,old);
}
const wchar_t* actionText(int i) {
    if (compact) switch(i) {
    case ShowWarnings: return tr(L"Warnings",L"Предупр.");
    case Group: return L"×N";
    case Save: return tr(L"Save",L"Лог");
    case Clear: return tr(L"Clear",L"Стереть");
    case Copy: return tr(L"Copy",L"Копия");
    }
    return labels[i].get();
}
void button(DRAWITEMSTRUCT& d,int i) {
    bool category=i<=ShowLua || i==ShowTurbo;
    bool on=(category && (i==ShowTurbo?Turbo:i)==filter) || (i==Group && grouped) || (i==Live && following);
    bool over=i==hover || d.itemState&ODS_FOCUS;
    COLORREF fill=i==Run?mint:on?ui::rgb(ui::selected):over?ui::rgb(ui::hover):category?base:panel;
    COLORREF color=i==Run?base:on?mint:category&&!over?muted:ink;
    if (d.itemState&ODS_SELECTED) {fill=ink;color=base;}
    FillRect(d.hDC,&d.rcItem,background);
    auto r=d.rcItem;
    if (over) {
        box(d.hDC,r,mint);
        InflateRect(&r,-px(1),-px(1));
    }
    box(d.hDC,r,fill);
    label(d.hDC,r,i==Older || i==Newer?title:normal,color,actionText(i),true);
}
void mark(HDC dc) {
    auto stroke=[&](COLORREF c,const std::initializer_list<POINT>& points) {
        auto pen=CreatePen(PS_SOLID,px(5),c);
        auto old=SelectObject(dc,pen);
        bool move=true;
        for (auto p:points) {
            int x=px(p.x+20),y=px(p.y+21);
            if (move) MoveToEx(dc,x,y,nullptr); else LineTo(dc,x,y);
            move=false;
        }
        SelectObject(dc,old);
        DeleteObject(pen);
    };
    stroke(mint,{{17,3},{9,3},{2,15},{4,19},{14,19},{18,11},{12,11}});
    stroke(ink,{{24,3},{38,3}});
    stroke(ink,{{31,3},{23,19}});
}
Text footerText() {
    if (noticeUntil) return notice;
    if (hover>=0) return hints[hover].get();
    if (!choices.empty()) {
        return tr(L"↑ ↓   Select      Tab   Complete      Esc   Dismiss",L"↑ ↓   Выбрать      Tab   Подставить      Esc   Скрыть");
    }
    return tr(L"↑ ↓   History      Tab   Complete      Ctrl+F   Search      Ctrl+S   Save log      /help   Shortcuts",
              L"↑ ↓   История      Tab   Подсказка      Ctrl+F   Поиск      Ctrl+S   Сохранить      /help   Клавиши");
}
void paint(HDC dc,RECT area) {
    int w=logical(area.right), h=logical(area.bottom);
    auto rect=[](int x,int y,int x2,int y2){return RECT{px(x),px(y),px(x2),px(y2)};};
    FillRect(dc,&area,background);
    mark(dc);
    label(dc,rect(74,11,215,52),title,ink,tr(L"Console",L"Консоль"));
    double fps=g_stats.last_avg_fps.load();
    wchar_t backend[48]{};
    swprintf(backend,std::size(backend),fps>0?L"%ls    %.0f FPS":L"%ls",
        g_stats.dxvk_active.load()?L"DXVK":L"Direct3D 9",fps);
    box(dc,rect(217,28,225,36),good);
    label(dc,rect(234,12,w-315,53),small,muted,backend);
    auto fieldBox=[&](RECT r,HWND fieldWindow) {
        box(dc,r,GetFocus()==fieldWindow?mint:ui::rgb(ui::line),12);
        InflateRect(&r,-px(1),-px(1));
        box(dc,r,panel,10);
    };
    fieldBox(rect(w-304,13,w-18,51),search);
    auto p=CreatePen(PS_SOLID,px(2),muted);
    auto oldPen=SelectObject(dc,p);
    auto oldBrush=SelectObject(dc,GetStockObject(NULL_BRUSH));
    Ellipse(dc,px(w-293),px(25),px(w-281),px(37));
    MoveToEx(dc,px(w-283),px(35),nullptr);
    LineTo(dc,px(w-279),px(39));
    SelectObject(dc,oldBrush);
    SelectObject(dc,oldPen);
    DeleteObject(p);
    box(dc,rect(w-89,20,w-26,44),ui::rgb(ui::line));
    label(dc,rect(w-89,20,w-26,44),small,muted,L"Ctrl F",true);
    box(dc,rect(18,102,w-18,103),ui::rgb(ui::line),0);
    box(dc,rect(18,h-122,w-18,h-121),ui::rgb(ui::line),0);
    int y=h-101;
    Text summary=std::to_wstring(projection.hits)+L" / "+std::to_wstring(buffer.size());
    if (!following) summary+=tr(L"   •   Paused",L"   •   Пауза");
    else summary=tr(L"Matches   ",L"Найдено   ")+summary;
    label(dc,rect(19,y-16,205,y+16),small,muted,summary.c_str());
    Text errors=tr(L"Errors  ",L"Ошибки  ")+std::to_wstring(buffer.errorCount());
    label(dc,rect(211,y-16,332,y+16),small,buffer.errorCount()?error:muted,errors.c_str());
    if (buffer.lostPieces || buffer.expired) {
        Text loss=compact?L"−":tr(L"Expired   ",L"Вытеснено   ");
        loss+=std::to_wstring(buffer.expired)+tr(L" lines",L" стр.");
        if (buffer.lostPieces)
            loss+=L"   −"+std::to_wstring(buffer.lostPieces)+tr(L" parts",L" фр.");
        label(dc,rect(330,y-16,w-192,y+16),small,warn,loss.c_str());
    } else if (!compact) {
        Text warnings=tr(L"Warnings  ",L"Предупреждения  ")+std::to_wstring(buffer.warningCount());
        label(dc,rect(330,y-16,w-192,y+16),small,buffer.warningCount()?warn:muted,warnings.c_str());
    }
    fieldBox(rect(18,h-71,w-148,h-30),input);
    label(dc,rect(30,h-71,45,h-30),title,mint,L"›");
    label(dc,rect(19,h-30,w-16,h),small,noticeUntil?noticeColor:muted,footerText().c_str());
}
void locale() {
    russian=g_cfg.ui_russian;
    SetWindowTextW(window,tr(L"GMod Turbo Console",L"Консоль GMod Turbo"));
    for (int i=0;i<ActionCount;++i) SetWindowTextW(buttons[i],labels[i].get());
    noticeUntil=0;
    RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);
}
void fonts() {
    auto font=[](int size,int weight,const wchar_t* face) {
        return CreateFontW(-px(size),0,0,0,weight,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,face);
    };
    auto old={title,normal,mono,small};
    title=font(23,600,L"Segoe UI Semibold");
    normal=font(15,500,L"Segoe UI");
    mono=font(17,400,L"Consolas");
    small=font(14,400,L"Segoe UI");
    for (auto h:{input,search,suggest}) if (h) SendMessageW(h,WM_SETFONT,WPARAM(h==search?normal:mono),TRUE);
    for (auto h:buttons) if (h) SendMessageW(h,WM_SETFONT,WPARAM(normal),FALSE);
    if (suggest) SendMessageW(suggest,LB_SETITEMHEIGHT,0,px(29));
    scaleLog();
    for (auto f:old) if (f) DeleteObject(f);
}
void action(int id) {
    switch(id) {
    case ShowAll:case ShowErrors:case ShowWarnings:case ShowLua:setFilter(id);break;
    case ShowTurbo:setFilter(Turbo);break;
    case Save:saveLog();break;
    case Copy:copyLog();break;
    case Group:grouped=!grouped;InvalidateRect(buttons[Group],nullptr,FALSE);flush(true);break;
    case Clear:clear();break;
    case Run:run();break;
    case Older:page(Projection::Earlier);break;
    case Newer:page(Projection::Later);break;
    case Live:page();break;
    }
}
LRESULT CALLBACK hoverProc(HWND h,UINT m,WPARAM k,LPARAM l,UINT_PTR,DWORD_PTR id) {
    if (m==WM_MOUSEMOVE && hover!=int(id)) {
        hover=int(id);
        TRACKMOUSEEVENT t{sizeof(t),TME_LEAVE,h,0};
        TrackMouseEvent(&t);
        InvalidateRect(h,nullptr,FALSE);
        refreshFooter();
    }
    if (m==WM_MOUSELEAVE && hover==int(id)) {
        hover=-1;
        InvalidateRect(h,nullptr,FALSE);
        refreshFooter();
    }
    return DefSubclassProc(h,m,k,l);
}
LRESULT CALLBACK proc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize={px(minWidth),px(minHeight)};
        return 0;
    case WM_DPICHANGED: {
        dpi=LOWORD(w);
        fonts();
        auto r=reinterpret_cast<RECT*>(l);
        SetWindowPos(h,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER|SWP_NOACTIVATE);
        return 0;
    }
    case WM_SIZE: if (w!=SIZE_MINIMIZED) layout(LOWORD(l),HIWORD(l)); return 0;
    case WM_CLOSE: closeConsole(); return 0;
    case WM_DESTROY: visible=false;return 0;
    case WM_NCDESTROY:
        window=logBox=search=input=suggest=nullptr;
        std::fill_n(buttons,ActionCount,nullptr);
        choices.clear();
        hover=-1;
        for (auto f:{title,normal,mono,small}) if (f) DeleteObject(f);
        title=normal=mono=small=nullptr;
        break;
    case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        SetTextColor(HDC(w),ink); SetBkColor(HDC(w),panel); return LRESULT(field);
    case WM_MEASUREITEM: {
        auto& d=*reinterpret_cast<MEASUREITEMSTRUCT*>(l);
        if (d.CtlID!=4) break;
        d.itemHeight=px(29);
        return TRUE;
    }
    case WM_DRAWITEM: {
        auto& d=*reinterpret_cast<DRAWITEMSTRUCT*>(l);
        if (d.CtlID==4) {
            auto r=d.rcItem;
            bool on=d.itemState&ODS_SELECTED;
            box(d.hDC,r,on?ui::rgb(ui::selected):panel,0);
            if (d.itemID<choices.size()) {
                r.left+=px(12);
                const auto& name=choices[d.itemID];
                label(d.hDC,r,mono,on?mint:ink,name.c_str());
                r.left+=px(119);
                for (auto& cmd:localCommands) if (name==cmd.name)
                    label(d.hDC,r,normal,muted,cmd.help.get());
            }
            return TRUE;
        }
        int i=int(d.CtlID)-100;
        if (i<0 || i>=ActionCount) break;
        button(d,i);
        return TRUE;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PRINTCLIENT:
    case WM_PAINT: {
        PAINTSTRUCT ps;
        auto dc=m==WM_PRINTCLIENT?HDC(w):BeginPaint(h,&ps);
        RECT r{}; GetClientRect(h,&r);
        paint(dc,r);
        if (m==WM_PAINT) EndPaint(h,&ps);
        return 0;
    }
    case WM_TIMER: {
        if (!g_cfg.modernConsole) {closeConsole();return 0;}
        if (russian!=g_cfg.ui_russian) locale();
        auto now=GetTickCount64();
        if (noticeUntil && now>=noticeUntil) {noticeUntil=0;refreshFooter();}
        static ULONGLONG refresh=0;
        if (now>=refresh) {
            RECT r{px(205),px(11),px(385),px(54)};
            InvalidateRect(h,&r,FALSE);
            refresh=now+1000;
        }
        flush();
        if (GetFocus()==input && !dismissed && !changing) updateChoices(false);
        return 0;
    }
    case WM_COMMAND: {
        HWND from=HWND(l);
        if (from==input && HIWORD(w)==EN_CHANGE && !changing) {
            pos=history.size();
            InvalidateRect(input,nullptr,TRUE);
            updateChoices(true);
        } else if (from==search && HIWORD(w)==EN_CHANGE) {
            InvalidateRect(search,nullptr,TRUE);
            term=lower(read(search)); flush(true);
        } else if (from==suggest && HIWORD(w)==LBN_SELCHANGE) accept();
        else if (LOWORD(w)>=100 && LOWORD(w)<100+ActionCount && HIWORD(w)==BN_CLICKED) {
            action(LOWORD(w)-100);
            SetFocus(input);
        }
        return 0;
    }
    }
    return DefWindowProcW(h,m,w,l);
}
bool create(HWND owner) {
    static auto rich=LoadLibraryW(L"Msftedit.dll");
    if (!rich) return false;
    auto app=GetModuleHandleW(nullptr);
    if (!background) {
        background=CreateSolidBrush(base);
        field=CreateSolidBrush(panel);
        WNDCLASSW wc{};
        wc.lpfnWndProc=proc;
        wc.hInstance=app;
        wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));
        wc.hbrBackground=background;
        wc.lpszClassName=L"GModTurbo.Console";
        if (!RegisterClassW(&wc)) return false;
    }
    dpi=std::max(96,int(GetDpiForWindow(owner)));
    input=search=logBox=suggest=nullptr;
    std::fill_n(buttons,ActionCount,nullptr);
    fonts();
    RECT r{}; GetWindowRect(owner,&r);
    int w=std::clamp(int(r.right-r.left)-px(80),px(minWidth),px(1080));
    int h=std::clamp(int(r.bottom-r.top)-px(100),px(minHeight),px(730));
    window=CreateWindowExW(WS_EX_TOOLWINDOW,L"GModTurbo.Console",L"GMod Turbo",
        WS_POPUP|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_MAXIMIZEBOX|WS_CLIPCHILDREN,
        (r.left+r.right-w)/2,(r.top+r.bottom-h)/2,w,h,owner,nullptr,app,nullptr);
    if (!window) return false;
    BOOL dark=TRUE;
    DwmSetWindowAttribute(window,20,&dark,sizeof(dark));
    DwmSetWindowAttribute(window,35,&base,sizeof(base));
    auto child=[&](const wchar_t* cls,int id,DWORD style,HFONT font) {
        HWND c=CreateWindowExW(0,cls,L"",WS_CHILD|style,0,0,1,1,window,HMENU(INT_PTR(id)),app,nullptr);
        SendMessageW(c,WM_SETFONT,WPARAM(font),0);
        if (id<100 && !SetWindowSubclass(c,editProc,1,0)) return HWND(nullptr);
        if (id>=100 && !SetWindowSubclass(c,hoverProc,1,id-100)) return HWND(nullptr);
        return c;
    };
    logBox=child(L"RICHEDIT50W",1,WS_VISIBLE|ES_MULTILINE|ES_READONLY|ES_NOHIDESEL|WS_VSCROLL|ES_AUTOVSCROLL,mono);
    search=child(L"EDIT",2,WS_VISIBLE|ES_AUTOHSCROLL,normal);
    input=child(L"EDIT",3,WS_VISIBLE|ES_AUTOHSCROLL,mono);
    suggest=child(L"LISTBOX",4,LBS_NOTIFY|LBS_OWNERDRAWFIXED|LBS_HASSTRINGS|LBS_NOINTEGRALHEIGHT|WS_VSCROLL,mono);
    for (int i=0;i<ActionCount;++i) buttons[i]=child(L"BUTTON",100+i,WS_VISIBLE|BS_OWNERDRAW,normal);
    if (!logBox || !input || !search || !suggest || std::find(buttons,buttons+ActionCount,nullptr)!=buttons+ActionCount) {
        DestroyWindow(window);
        return false;
    }
    SendMessageW(input,EM_SETLIMITTEXT,16384,0);
    SendMessageW(search,EM_SETLIMITTEXT,256,0);
    scaleLog();
    locale();
    SendMessageW(logBox,EM_SETBKGNDCOLOR,0,base);
    SendMessageW(logBox,EM_EXLIMITTEXT,0,limit*3);
    SendMessageW(logBox,EM_SETUNDOLIMIT,0,0);

    GetClientRect(window,&r);
    layout(r.right,r.bottom);
    if (buffer.size() || !term.empty() || filter) resetView();
    return true;
}
LRESULT CALLBACK gameProc(HWND h,UINT m,WPARAM k,LPARAM l) {
    if (k==VK_F11 && (m==WM_KEYDOWN || m==WM_SYSKEYDOWN) &&
        g_cfg.enable_hotkeys && GetForegroundWindow()==h) {
        hotkeys::f11.edge(hotkeys::choose(GetKeyState(VK_CONTROL)<0,GetKeyState(VK_SHIFT)<0,
                                         GetKeyState(VK_MENU)<0 || (l&(1<<29))), (l&(1<<30))!=0);
    }
    if (TurboMenu_Input(h,m,k,l)) return 0;
    if (visible && m==WM_ACTIVATE && LOWORD(k)!=WA_INACTIVE && HWND(l)==window) {
        visible=false;
        KillTimer(window,1);
        ShowWindow(window,SW_HIDE);
    }
    if (visible && m==WM_CHAR && grave(0,l)) return 0;
    if (g_cfg.modernConsole && ready && m==WM_KEYDOWN && grave(k,l)) {
        if (l&(1<<30)) return 0;
        bool ctrl=GetKeyState(VK_CONTROL)<0;
        if (visible) { closeConsole(ctrl); return 0; }
        if (ctrl) { queue(L"showconsole"); return 0; }
        if (window || create(h)) {
            ClipCursor(nullptr);
            if (russian!=g_cfg.ui_russian) locale();
            visible=true;
            ShowWindow(window,SW_SHOW);
            SetForegroundWindow(window);
            SetFocus(input);
            flush();
            SetTimer(window,1,75,nullptr);
            return 0;
        }
    }
    auto orig=previous.load();
    if (m==WM_NCDESTROY) game=nullptr;
    return CallWindowProcW(orig,h,m,k,l);
}
} // namespace

void attach(HWND h) {
    if (!h || game || !IsWindow(h)) return;
    previous=reinterpret_cast<WNDPROC>(GetWindowLongPtrW(h,GWLP_WNDPROC));
    if (!previous) return;
    previous=reinterpret_cast<WNDPROC>(SetWindowLongPtrW(h,GWLP_WNDPROC,LONG_PTR(gameProc)));
    if (previous) game=h;
}
} // namespace console
