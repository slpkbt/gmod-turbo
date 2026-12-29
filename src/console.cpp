#include "config.h"
#include "console.h"
#include <commctrl.h>
#include <richedit.h>
#include <dwmapi.h>
#include <algorithm>
#include <deque>
#include <mutex>
#include <vector>

namespace console {
namespace {
using Text = std::wstring;
constexpr COLORREF base=RGB(17,20,27), panel=RGB(30,35,46), ink=RGB(226,232,242),
    muted=RGB(154,168,190), mint=RGB(98,226,193), error=RGB(255,124,130), warn=RGB(255,202,107);
constexpr int limit=1500000;
Text wide(const char* p) {
    if (!p || !*p) return {};
    int n=MultiByteToWideChar(CP_UTF8,0,p,-1,nullptr,0);
    if (!n) return {};
    Text t(n,0);
    MultiByteToWideChar(CP_UTF8,0,p,-1,t.data(),n);
    t.pop_back();
    return t;
}
std::string utf8(const Text& t) {
    int n=WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),nullptr,0,nullptr,nullptr);
    std::string s(n,0);
    WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),s.data(),n,nullptr,nullptr);
    return s;
}
Text lower(Text t) {
    CharLowerBuffW(t.data(),DWORD(t.size()));
    return t;
}
Text read(HWND h) {
    Text s(GetWindowTextLengthW(h)+1,0);
    s.resize(GetWindowTextW(h,s.data(),int(s.size())));
    return s;
}

struct Part { Text text; COLORREF color; };
struct Line {
    std::vector<Part> parts;
    Text key;
    int kind=0;
    void classify() {
        if (key.find(L"error")!=Text::npos || key.find(L"ошиб")!=Text::npos ||
            key.find(L"failed")!=Text::npos || key.find(L"unknown command")!=Text::npos) kind=1;
        else if (key.find(L"warn")!=Text::npos || key.find(L"missing")!=Text::npos) kind=2;
    }
    bool matches(int filter,const Text& term) const {
        return (!filter || filter==kind || (filter==3 && key.find(L"lua")!=Text::npos))
            && key.find(term)!=Text::npos;
    }
};
std::mutex lock;
std::deque<Part> pending;
std::deque<std::string> commands;
size_t pendingBytes=0;
std::vector<Text> names,arguments;
Text request,answer;
unsigned revision=0;
std::atomic<bool> ready{},visible{};
std::atomic<bool> queued{};

// IConsoleDisplayFunc has three slots and no virtual destructor.
struct Display {
    void push(const char* msg,COLORREF color=ink) {
        if (!msg || !*msg) return;
        auto s=wide(msg);
        std::lock_guard guard(lock);
        pendingBytes+=s.size();
        pending.push_back({std::move(s),color});
        while (pending.size()>12000 || pendingBytes>limit) {
            pendingBytes-=pending.front().text.size();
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
    if (memcmp(slot(engine,106),"\x48\x8b\xca\xe9",4) ||
        memcmp(slot(vars,16),"\x48\x8b\x41\x50\xc3",5) ||
        memcmp(slot(vars,21),"\x48\x89\x54\x24\x10\x53",6)) return false;
    submit=reinterpret_cast<Submit>(slot(engine,106));
    reinterpret_cast<void(*)(void*,Display*)>(slot(vars,21))(vars,&display);
    TurboLog("Turbo console: attached engine display and command buffer");
    return true;
}
void indexCommands() {
    auto first=reinterpret_cast<Entry*(*)(void*)>(slot(vars,16));
    std::vector<Text> list;
    int count=0;
    for (auto p=first(vars); p && ++count<65536; p=p->next) {
        if (p->name && *p->name && !(p->flags & (2|16))) list.push_back(wide(p->name));
    }
    std::sort(list.begin(),list.end());
    std::lock_guard guard(lock);
    names.swap(list);
}
void queue(const Text& t) {
    std::lock_guard guard(lock);
    commands.push_back(utf8(t)+"\n");
    queued=true;
}
} // namespace

void cycle(void* lua,bool client,Complete complete) {
    static ULONGLONG retry=0, lastIndex=0;
    const auto now=GetTickCount64();
    if (!ready) {
        if (now<retry) return;
        retry=now+5000;
        if (!connect()) { TurboLog("Turbo console: unavailable, retaining native key"); return; }
        ready=true;
    }
    if (!visible && !queued) { lastIndex=0; return; }
    if (!visible) lastIndex=0;
    if (visible && now-lastIndex>2500) { lastIndex=now; indexCommands(); }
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
HWND window,logBox,input,search,suggest,buttons[7];
std::atomic<HWND> game{};
HFONT normal,mono,title;
HBRUSH field,background;
std::atomic<WNDPROC> previous{};
int filter=0;
Text term,draft;
std::deque<Text> history;
size_t pos=0;
std::deque<Line> lines;
Line tail;
size_t length=0;
std::vector<Text> choices;
bool changing=false, dismissed=false;

void append(const Text& t,COLORREF color) {
    CHARFORMAT2W cf{};
    cf.cbSize=sizeof(cf);
    cf.dwMask=CFM_COLOR;
    cf.crTextColor=color;
    SendMessageW(logBox,EM_SETCHARFORMAT,SCF_SELECTION,LPARAM(&cf));
    SendMessageW(logBox,EM_REPLACESEL,FALSE,LPARAM(t.c_str()));
}
void drawLine(const Line& l,bool newline) {
    if (!l.matches(filter,term)) return;
    for (auto& p:l.parts) append(p.text,l.kind==1?error:l.kind==2?warn:p.color);
    if (newline) append(L"\r",ink);
}
void flush(bool reset=false) {
    std::deque<Part> parts;
    {
        std::lock_guard guard(lock);
        parts.swap(pending);
        pendingBytes=0;
    }
    if (!reset && parts.empty()) return;
    CHARRANGE selection{};
    SendMessageW(logBox,EM_EXGETSEL,0,LPARAM(&selection));
    POINT scroll{};
    SendMessageW(logBox,EM_GETSCROLLPOS,0,LPARAM(&scroll));
    SCROLLINFO si{sizeof(si),SIF_ALL};
    GetScrollInfo(logBox,SB_VERT,&si);
    bool follow=selection.cpMin==selection.cpMax && si.nPos+int(si.nPage)>=si.nMax-2;
    size_t start=lines.size();
    int replace=tail.matches(filter,term)?int(tail.key.size()):0;
    for (auto& p:parts) {
        for (size_t i=0;i<p.text.size();) {
            auto j=p.text.find(L'\n',i);
            Text s=p.text.substr(i,j-i);
            std::erase(s,L'\r');
            tail.key+=lower(s);
            if (!s.empty()) tail.parts.push_back({std::move(s),p.color});
            if (j==Text::npos && tail.key.size()<65536) break;
            tail.classify();
            length+=tail.key.size()+1;
            lines.emplace_back(std::move(tail));
            tail={};
            if (j==Text::npos) break;
            i=j+1;
        }
    }
    LONG removed=0;
    while (lines.size()>10000 || length>limit) {
        auto& l=lines.front();
        if (l.matches(filter,term)) removed+=LONG(l.key.size()+1);
        length-=l.key.size()+1;
        lines.pop_front();
        if (start) --start;
    }
    SendMessageW(logBox,WM_SETREDRAW,FALSE,0);
    if (reset) {
        SetWindowTextW(logBox,L"");
        start=0;
        follow=true;
    } else {
        if (removed) {
            SendMessageW(logBox,EM_SETSEL,0,removed);
            SendMessageW(logBox,EM_REPLACESEL,FALSE,LPARAM(L""));
            selection.cpMin=std::max(0L,selection.cpMin-removed);
            selection.cpMax=std::max(0L,selection.cpMax-removed);
        }
        SendMessageW(logBox,EM_SETSEL,-1,-1);
        CHARRANGE end{-1,-1};
        SendMessageW(logBox,EM_EXSETSEL,0,LPARAM(&end));
        SendMessageW(logBox,EM_EXGETSEL,0,LPARAM(&end));
        if (replace) {
            SendMessageW(logBox,EM_SETSEL,std::max(0L,end.cpMax-replace),-1);
            SendMessageW(logBox,EM_REPLACESEL,FALSE,LPARAM(L""));
        }
    }
    for (size_t i=start;i<lines.size();++i) drawLine(lines[i],true);
    drawLine(tail,false);
    if (follow) SendMessageW(logBox,WM_VSCROLL,SB_BOTTOM,0);
    else {
        SendMessageW(logBox,EM_EXSETSEL,0,LPARAM(&selection));
        SendMessageW(logBox,EM_SETSCROLLPOS,0,LPARAM(&scroll));
    }
    SendMessageW(logBox,WM_SETREDRAW,TRUE,0);
    InvalidateRect(logBox,nullptr,FALSE);
}
void clear() {
    {
        std::lock_guard guard(lock);
        pending.clear();
        pendingBytes=0;
    }
    lines.clear();
    tail={};
    length=0;
    SetWindowTextW(logBox,L"");
    queue(L"clear");
}
void hideChoices() {
    dismissed=true;
    choices.clear();
    ShowWindow(suggest,SW_HIDE);
}
void fill(const Text& t) {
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
    if (changed) dismissed=false;
    Text t=read(input), q=lower(t);
    std::vector<Text> found;
    {
        std::lock_guard guard(lock);
        auto sep=q.find(L' ');
        if (changed) {
            arguments.clear();
            answer.clear();
            request=sep==Text::npos?L"":t;
            ++revision;
        }
        if (answer==t) found=arguments;
        if (!q.empty() && found.empty()) {
            Text prefix;
            if (sep!=Text::npos) {
                if (q.substr(0,sep)!=L"help" && q.substr(0,sep)!=L"find" && q.substr(0,sep)!=L"toggle")
                    q.clear();
                prefix=t.substr(0,sep+1);
                if (!q.empty()) q.erase(0,sep+1);
            }
            for (auto& name:names) {
                if (found.size()>=7 || q.empty()) break;
                if (CompareStringOrdinal(name.data(),int(std::min(q.size(),name.size())),q.data(),int(q.size()),TRUE)==CSTR_EQUAL)
                    found.push_back(prefix+name);
            }
        }

    }
    if (choices==found) return;
    choices=std::move(found);
    SendMessageW(suggest,LB_RESETCONTENT,0,0);
    for (auto& s:choices) SendMessageW(suggest,LB_ADDSTRING,0,LPARAM(s.c_str()));
    SendMessageW(suggest,LB_SETCURSEL,0,0);
    RECT r{};
    GetClientRect(window,&r);
    int h=int(std::min<size_t>(7,choices.size()))*int(SendMessageW(suggest,LB_GETITEMHEIGHT,0,0))+4;
    SetWindowPos(suggest,HWND_TOP,22,r.bottom-77-h,r.right-44,h,
        SWP_NOACTIVATE|(choices.empty()?SWP_HIDEWINDOW:SWP_SHOWWINDOW));
}
void run() {
    auto cmd=read(input);
    if (utf8(cmd).size()>1023) {
        display.push("Команда длиннее 1023 байт. Сократите текст.\n",error);
        return;
    }
    if (cmd.find_first_not_of(L" \t")==Text::npos) return;
    if (history.empty() || history.back()!=cmd) history.push_back(cmd);
    if (history.size()>500) history.pop_front();
    pos=history.size();
    draft.clear();
    fill(L"");
    if (lower(cmd)==L"clear") { clear(); return; }
    display.push(utf8(L"› "+cmd+L"\n").c_str(),mint);
    queue(cmd);
    flush();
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
LRESULT CALLBACK editProc(HWND h,UINT m,WPARAM k,LPARAM l,UINT_PTR,DWORD_PTR) {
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
            static int zoom=100;
            zoom=k=='0'?100:std::clamp(zoom+((k==VK_OEM_PLUS || k==VK_ADD)?10:-10),60,200);
            SendMessageW(logBox,EM_SETZOOM,zoom,100);
            return 0;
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
            if (!choices.empty()) {
                int i=int(SendMessageW(suggest,LB_GETCURSEL,0,0)), n=int(choices.size());
                SendMessageW(suggest,LB_SETCURSEL,(i+n+(k==VK_UP?-1:1))%n,0);
            } else {
                if (pos==history.size()) draft=read(input);
                if (k==VK_UP && pos) --pos;
                if (k==VK_DOWN && pos<history.size()) ++pos;
                fill(pos<history.size()?history[pos]:draft);
            }
            return 0;
        }
    }
    if (m==WM_CHAR && (k==1 || k==3 || k==6 || k==12 || k==13 || k==9 || k==22 || k==24 || k==27 || grave(0,l))) return 0;
    if (m==WM_SETFOCUS && h==input && !changing && read(input).empty()) dismissed=false;
    if (m==WM_SETFOCUS && h!=input && h!=suggest) hideChoices();
    return DefSubclassProc(h,m,k,l);
}

constexpr const wchar_t* labels[]={L"Все",L"Ошибки",L"Предупреждения",L"Lua",L"Копировать",L"Очистить",L"Выполнить"};
constexpr int widths[]={53,82,148,52,108,91};
void layout(int w,int h) {
    if (!input || !buttons[6]) return;
    MoveWindow(search,w-300,20,270,24,TRUE);
    int x=18;
    for (int i=0;i<6;i++) {
        if (i==4) x=w-224;
        MoveWindow(buttons[i],x,64,widths[i],30,TRUE);
        x+=widths[i]+6;
    }
    MoveWindow(logBox,22,108,w-44,h-190,TRUE);
    MoveWindow(input,45,h-59,w-198,25,TRUE);
    MoveWindow(buttons[6],w-131,h-66,113,38,TRUE);
    if (!choices.empty()) hideChoices();
    InvalidateRect(window,nullptr,TRUE);
}
void box(HDC dc,RECT r,COLORREF c) {
    auto b=CreateSolidBrush(c);
    auto old=SelectObject(dc,b);
    auto pen=SelectObject(dc,GetStockObject(NULL_PEN));
    RoundRect(dc,r.left,r.top,r.right,r.bottom,10,10);
    SelectObject(dc,pen);
    SelectObject(dc,old);
    DeleteObject(b);
}
void label(HDC dc,RECT r,HFONT f,COLORREF c,const wchar_t* value,bool center=false) {
    auto old=SelectObject(dc,f);
    SetBkMode(dc,TRANSPARENT);
    SetTextColor(dc,c);
    DrawTextW(dc,value,-1,&r,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX|(center?DT_CENTER:DT_LEFT));
    SelectObject(dc,old);
}
LRESULT CALLBACK proc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize={640,390};
        return 0;
    case WM_SIZE: if (w!=SIZE_MINIMIZED) layout(LOWORD(l),HIWORD(l)); return 0;
    case WM_CLOSE: closeConsole(); return 0;
    case WM_DESTROY: visible=false; window=nullptr; return 0;
    case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        SetTextColor(HDC(w),ink); SetBkColor(HDC(w),panel); return LRESULT(field);
    case WM_DRAWITEM: {
        auto& d=*reinterpret_cast<DRAWITEMSTRUCT*>(l);
        int i=int(d.CtlID)-100;
        if (i<0 || i>6) break;
        bool active=i==filter || i==6;
        FillRect(d.hDC,&d.rcItem,background);
        box(d.hDC,d.rcItem,d.itemState&ODS_SELECTED?muted:active?mint:panel);
        label(d.hDC,d.rcItem,normal,active?base:ink,labels[i],true);
        return TRUE;
    }
    case WM_PRINTCLIENT:
    case WM_PAINT: {
        PAINTSTRUCT ps;
        auto dc=m==WM_PRINTCLIENT?HDC(w):BeginPaint(h,&ps);
        RECT r{}; GetClientRect(h,&r);
        int a=r.right,b=r.bottom;
        box(dc,{18,16,23,44},mint);
        label(dc,{34,10,290,50},title,ink,L"Turbo  /  Консоль");
        box(dc,{a-312,12,a-18,50},panel);
        label(dc,{a-411,12,a-322,50},normal,muted,L"Поиск  Ctrl+F",true);
        box(dc,{18,b-66,a-139,b-28},panel);
        label(dc,{29,b-66,45,b-28},mono,mint,L"›");
        label(dc,{19,b-27,a-15,b},normal,muted,L"↑ ↓  История     Tab  Подсказка     Ctrl+F  Поиск     Ctrl+Ё  Стандартная консоль");
        if (m==WM_PAINT) EndPaint(h,&ps);
        return 0;
    }
    case WM_TIMER:
        flush();
        if (GetFocus()==input && !dismissed && !changing) updateChoices(false);
        return 0;
    case WM_COMMAND: {
        HWND from=HWND(l);
        if (from==input && HIWORD(w)==EN_CHANGE && !changing) {
            pos=history.size();
            updateChoices(true);
        } else if (from==search && HIWORD(w)==EN_CHANGE) {
            term=lower(read(search)); flush(true);
        } else if (from==suggest && HIWORD(w)==LBN_SELCHANGE) accept();
        else if (LOWORD(w)>=100 && LOWORD(w)<=106 && HIWORD(w)==BN_CLICKED) {
            int i=LOWORD(w)-100;
            if (i<4) {
                filter=i;
                for (int j=0;j<4;++j) InvalidateRect(buttons[j],nullptr,FALSE);
                flush(true);
            } else if (i==4) {
                CHARRANGE sel{};
                SendMessageW(logBox,EM_EXGETSEL,0,LPARAM(&sel));
                if (sel.cpMin==sel.cpMax) SendMessageW(logBox,EM_SETSEL,0,-1);
                SendMessageW(logBox,WM_COPY,0,0);
                SendMessageW(logBox,EM_EXSETSEL,0,LPARAM(&sel));
            } else if (i==5) clear();
            else run();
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
        auto font=[](int size,int weight,const wchar_t* face) {
            return CreateFontW(-size,0,0,0,weight,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,face);
        };
        title=font(22,600,L"Segoe UI");
        normal=font(15,500,L"Segoe UI");
        mono=font(17,400,L"Consolas");
        WNDCLASSW wc{};
        wc.lpfnWndProc=proc;
        wc.hInstance=app;
        wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));
        wc.hbrBackground=background;
        wc.lpszClassName=L"GModTurbo.Console";
        if (!RegisterClassW(&wc)) return false;
    }
    RECT r{}; GetWindowRect(owner,&r);
    int w=std::clamp(int(r.right-r.left)-80,640,1080);
    int h=std::clamp(int(r.bottom-r.top)-100,390,730);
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
        return c;
    };
    logBox=child(L"RICHEDIT50W",1,WS_VISIBLE|ES_MULTILINE|ES_READONLY|ES_NOHIDESEL|WS_VSCROLL|ES_AUTOVSCROLL,mono);
    search=child(L"EDIT",2,WS_VISIBLE|ES_AUTOHSCROLL,normal);
    input=child(L"EDIT",3,WS_VISIBLE|ES_AUTOHSCROLL,mono);
    suggest=child(L"LISTBOX",4,LBS_NOTIFY|LBS_NOINTEGRALHEIGHT|WS_VSCROLL,mono);
    for (int i=0;i<7;++i) buttons[i]=child(L"BUTTON",100+i,WS_VISIBLE|BS_OWNERDRAW,normal);
    if (!logBox || !input || !search || !suggest || std::find(buttons,buttons+7,nullptr)!=buttons+7) {
        DestroyWindow(window);
        return false;
    }
    SendMessageW(input,EM_SETLIMITTEXT,1023,0);
    SendMessageW(search,EM_SETCUEBANNER,TRUE,LPARAM(L"Фильтр сообщений"));
    SendMessageW(input,EM_SETCUEBANNER,TRUE,LPARAM(L"Введите команду"));
    SendMessageW(logBox,EM_SETBKGNDCOLOR,0,base);
    SendMessageW(logBox,EM_EXLIMITTEXT,0,limit*3);
    SendMessageW(logBox,EM_SETUNDOLIMIT,0,0);

    GetClientRect(window,&r);
    layout(r.right,r.bottom);
    return true;
}
LRESULT CALLBACK gameProc(HWND h,UINT m,WPARAM k,LPARAM l) {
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
