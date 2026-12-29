#include "updates.h"
#include "config.h"
#include <wincrypt.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

namespace updates {
namespace {
std::atomic<int> command{-1};
std::atomic<uint64_t> epoch{}, until{};
std::mutex publishLock;
View ui{}, state{};
std::wstring vault, work, ini, token;
std::string ignored;
uint64_t deferred{};
HANDLE child{};
bool init{}, automaticChecked{}, watching{}, notified{}, restart{}, manual{}, healthSent{};
uint64_t next{};

struct Handle {
    HANDLE h;
    ~Handle(){if(h && h!=INVALID_HANDLE_VALUE)CloseHandle(h);}
};
bool regular(const std::wstring& path,bool dir=false) {
    DWORD a=GetFileAttributesW(path.c_str());
    return a!=INVALID_FILE_ATTRIBUTES && !(a&FILE_ATTRIBUTE_REPARSE_POINT) && bool(a&FILE_ATTRIBUTE_DIRECTORY)==dir;
}
std::string load(const std::wstring& path,DWORD limit=32768) {
    if(!regular(path))return {};
    Handle f{CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
    LARGE_INTEGER length{};
    if(!GetFileSizeEx(f.h,&length) || length.QuadPart<1 || length.QuadPart>limit)return {};
    std::string result(size_t(length.QuadPart),0);
    DWORD read{};
    if(!ReadFile(f.h,result.data(),DWORD(result.size()),&read,nullptr) || read!=result.size())return {};
    return result;
}
bool write(const std::wstring& path,const char* value) {
    const auto tmp=path+L".tmp";
    DWORD n=DWORD(std::strlen(value)),w{};
    {
        Handle out{CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
        if(out.h==INVALID_HANDLE_VALUE || !WriteFile(out.h,value,n,&w,nullptr) || w!=n)return false;
    }
    return MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_WRITE_THROUGH)!=0;
}
// Verify the helper under a read lock held through CreateProcessW. The old
// cached copy also works if power failed between the helper and proxy swaps.
bool pinned(HANDLE file) {
    HCRYPTPROV provider{};
    HCRYPTHASH hash{};
    if(file==INVALID_HANDLE_VALUE || !CryptAcquireContextW(&provider,nullptr,nullptr,PROV_RSA_AES,CRYPT_VERIFYCONTEXT))return false;
    BYTE buf[16384],out[32];
    DWORD length=sizeof out,n{};
    bool ok=CryptCreateHash(provider,CALG_SHA_256,0,0,&hash)!=0;
    while(ok) {
        if(!ReadFile(file,buf,sizeof buf,&n,nullptr)){ok=false;break;}
        if(!n)break;
        ok=CryptHashData(hash,buf,n,0)!=0;
    }
    ok=ok && CryptGetHashParam(hash,HP_HASHVAL,out,&length,0) && length==32;
    if(hash)CryptDestroyHash(hash);
    CryptReleaseContext(provider,0);
    if(!ok)return false;
    char hex[65]{};
    for(size_t i=0;i<32;i++)std::snprintf(hex+2*i,3,"%02x",unsigned(out[i]));
    return std::strcmp(hex,TURBO_WORKER_HASH)==0;
}
std::wstring wide(const std::string& ascii){return {ascii.begin(),ascii.end()};}
void publish(Phase phase) {
    state.phase=phase;
    {
        std::lock_guard guard(publishLock);
        ui=state;
    }
    epoch.fetch_add(1,std::memory_order_release);
    bool offer=phase==Phase::Available || phase==Phase::Ready;
    until.store(offer?GetTickCount64()+18000:0);
    TurboLog("[Updates] %s phase=%d target=%s",TURBO_VERSION,int(phase),state.version);
}
void begin(const wchar_t* op) {
    if(child || !regular(vault,true) || !regular(work,true)) {publish(Phase::Failed);return;}
    auto worker=work+L"\\worker-"+wide(TURBO_WORKER_HASH)+L".exe";
    auto src=std::wstring(g_moduleDir)+L"\\GModTurbo.Update.exe";
    auto open=[](const std::wstring& path) {
        return CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    };
    Handle lock{open(worker)};
    if(!regular(worker) || !pinned(lock.h)) {
        if(lock.h!=INVALID_HANDLE_VALUE)CloseHandle(lock.h);
        lock.h=INVALID_HANDLE_VALUE;
        Handle source{open(src)};
        if(!regular(src) || !pinned(source.h)){publish(Phase::Invalid);return;}
        auto tmp=worker+L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
        if(!CopyFileW(src.c_str(),tmp.c_str(),TRUE)){publish(Phase::Failed);return;}
        if(!MoveFileExW(tmp.c_str(),worker.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){
            DeleteFileW(tmp.c_str());publish(Phase::Failed);return;
        }
        lock.h=open(worker);
        if(!regular(worker) || !pinned(lock.h)){publish(Phase::Invalid);return;}
    }
    HCRYPTPROV provider{};
    BYTE bytes[16];
    if(!CryptAcquireContextW(&provider,nullptr,nullptr,PROV_RSA_AES,CRYPT_VERIFYCONTEXT)) {publish(Phase::Failed);return;}
    bool generated=CryptGenRandom(provider,sizeof bytes,bytes)!=0;
    CryptReleaseContext(provider,0);
    if(!generated){publish(Phase::Failed);return;}
    char id[33]{};
    for(size_t i=0;i<16;i++)std::snprintf(id+i*2,3,"%02x",unsigned(bytes[i]));
    token=work+L"\\"+wide(id);
    std::wstring line=L"\""+worker+L"\" "+std::to_wstring(GetCurrentProcessId())+L" "+wide(id)+L" "+op+
        (state.experimental?L" experimental ":L" stable ")+(state.version[0]?wide(state.version):L"-");
    PROCESS_INFORMATION proc{};
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags=STARTF_USESHOWWINDOW;si.wShowWindow=SW_HIDE;
    if(!CreateProcessW(worker.c_str(),line.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,work.c_str(),&si,&proc)) {
        publish(Phase::Failed);
        return;
    }
    CloseHandle(proc.hThread);
    child=proc.hProcess;
    notified=healthSent=restart=false;
    manual=!wcscmp(op,L"manual");
    watching=!wcscmp(op,L"health");
    publish(!wcscmp(op,L"download")?Phase::Downloading:Phase::Checking);
}
bool option(const wchar_t* key,const std::wstring& val) {
    return WritePrivateProfileStringW(L"Updates",key,val.c_str(),ini.c_str())!=0;
}
BOOL CALLBACK closeGame(HWND wnd,LPARAM) {
    DWORD pid=0;
    GetWindowThreadProcessId(wnd,&pid);
    RECT r{};
    if(pid==GetCurrentProcessId() && IsWindowVisible(wnd) && GetClientRect(wnd,&r) && r.right>=600 && r.bottom>=340){
        wchar_t name[128]{};
        GetClassNameW(wnd,name,128);
        if(!_wcsicmp(name,L"Valve001") || !_wcsicmp(name,L"SDL_app")){
            PostMessageW(wnd,WM_CLOSE,0,0);
            return FALSE;
        }
    }
    return TRUE;
}
void collect() {
    bool done=WaitForSingleObject(child,0)==WAIT_OBJECT_0;
    if(!done && (state.phase==Phase::Scheduled || state.phase==Phase::Recovering))return;
    if(!done && watching && !healthSent && g_stats.startupPresents.load(std::memory_order_relaxed)>=30)
        healthSent=write(token+L".health",TURBO_VERSION);
    std::string payload=load(token+L".out");
    if(done) {
        CloseHandle(child);child=nullptr;
        DeleteFileW((token+L".out").c_str());
    }
    size_t p=0;
    auto field=[&]()->std::string{
        size_t end=payload.find('\n',p);
        if(end==std::string::npos)return {};
        auto result=payload.substr(p,end-p);
        p=end+1;return result;
    };
    auto phase=field();
    if(!done && phase!="Ready" && phase!="Scheduled" && phase!="Recovering")return;
    if(!done && phase=="Ready" && notified)return;
    if(phase=="Scheduled") {
        publish(Phase::Scheduled);
        if(restart){restart=false;EnumWindows(closeGame,0);}
    } else if(phase=="Ready" || phase=="Available") {
        auto version=field(),date=field(),size=field();
        if(version.empty() || version.size()>=sizeof state.version || version.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ+.-")!=std::string::npos ||
           date.size()!=10 || size.empty() || size.find_first_not_of("0123456789")!=std::string::npos) {publish(Phase::Invalid);return;}
        if(phase=="Available" && !manual && version==ignored) {publish(Phase::Skipped);return;}
        std::strcpy(state.version,version.c_str());
        std::strcpy(state.date,date.c_str());
        state.size=std::strtoull(size.c_str(),nullptr,10);
        size_t n=std::min(payload.size()-p,sizeof state.notes-1);
        while(n && p+n<payload.size() && (payload[p+n]&0xc0)==0x80)--n;
        std::memcpy(state.notes,payload.data()+p,n);
        state.notes[n]=0;
        notified=true;
        publish(phase=="Ready"?Phase::Ready:Phase::Available);
    } else {
        static const std::pair<const char*,Phase> phases[]={{"Idle",Phase::Idle},{"Installed",Phase::Installed},
            {"Current",Phase::Current},{"Offline",Phase::Offline},{"Limited",Phase::Limited},{"Invalid",Phase::Invalid},
            {"Cancelled",Phase::Cancelled},{"Recovering",Phase::Recovering},{"Reverted",Phase::Reverted}};
        for(auto [name,value]:phases)if(name==phase){publish(value);return;}
        publish(Phase::Failed);
    }
}
bool managed{};
void setup() {
    init=true;
    vault=std::wstring(g_moduleDir)+L"\\_gmod_turbo_v7";
    auto journal=vault+L"\\state.json";
    if(!regular(vault,true) || !regular(journal)){publish(Phase::Unmanaged);return;}
    auto json=load(journal,1024*1024);
    const auto h=json.find("\"History\"");
    const auto first=h==std::string::npos?std::string::npos:json.find_first_not_of(": [\n\r\t",h+9);
    if(first==std::string::npos || json[first]!='{'){publish(Phase::Unmanaged);return;}
    work=vault+L"\\updates";
    CreateDirectoryW(work.c_str(),nullptr);
    if(!regular(work,true)){publish(Phase::Failed);return;}
    ini=work+L"\\preferences.ini";
    if(GetFileAttributesW(ini.c_str())!=INVALID_FILE_ATTRIBUTES && !regular(ini)){publish(Phase::Failed);return;}
    managed=true;
    state.automatic=GetPrivateProfileIntW(L"Updates",L"Automatic",1,ini.c_str())!=0;
    state.experimental=GetPrivateProfileIntW(L"Updates",L"Experimental",0,ini.c_str())!=0;
    wchar_t buf[128]{};
    GetPrivateProfileStringW(L"Updates",L"Skip",L"",buf,128,ini.c_str());
    ignored.assign(buf,buf+wcslen(buf));
    GetPrivateProfileStringW(L"Updates",L"Later",L"0",buf,128,ini.c_str());
    deferred=std::wcstoull(buf,nullptr,10);
    auto active=[&](const char* key){
        auto start=json.find(key);
        if(start==std::string::npos)return false;
        auto i=json.find_first_not_of(": \n\t\r",start+std::strlen(key));
        return i!=std::string::npos && json[i]=='{';
    };
    if(active("\"AwaitingHealth\"") || active("\"Pending\""))begin(L"health");
    else publish(Phase::Idle);
}
void handle(Action action) {
    if(!managed){publish(Phase::Unmanaged);return;}
    if(child) {
        if(state.phase!=Phase::Ready || (action!=Action::AfterExit && action!=Action::Restart && action!=Action::Cancel))return;
        restart=action==Action::Restart;
        if(!write(token+L".choice",restart?"restart":action==Action::AfterExit?"exit":"cancel"))publish(Phase::Failed);
        else publish(Phase::Downloading);
        return;
    }
    switch(action) {
        case Action::Check: automaticChecked=true;begin(L"manual");break;
        case Action::ToggleAuto:
            if(!option(L"Automatic",state.automatic?L"0":L"1")){publish(Phase::Failed);break;}
            state.automatic=!state.automatic;
            publish(state.phase);break;
        case Action::ToggleExperimental:
            if(!option(L"Experimental",state.experimental?L"0":L"1")){publish(Phase::Failed);break;}
            state.experimental=!state.experimental;
            state.version[0]=state.notes[0]=0;
            automaticChecked=true;begin(L"manual");break;
        case Action::Download: if(state.phase==Phase::Available)begin(L"download");break;
        case Action::Skip:
            if(state.phase==Phase::Available)publish(option(L"Skip",wide(state.version))?Phase::Skipped:Phase::Failed);
            break;
        case Action::Later:
            if(state.phase==Phase::Available)publish(option(L"Later",std::to_wstring(std::time(nullptr)+86400))?Phase::Later:Phase::Failed);
            break;
        default:break;
    }
}
} // namespace

bool notify() noexcept {return GetTickCount64()<until.load(std::memory_order_relaxed);}
uint64_t revision() noexcept {return epoch.load(std::memory_order_acquire);}
View view() noexcept {std::lock_guard guard(publishLock);return ui;}
bool request(Action action) noexcept {
    int old=-1;
    if(!command.compare_exchange_strong(old,int(action)))return false;
    until.store(0);return true;
}
// Called from the existing low-priority watcher. Present only sees a
// timestamp, and a settings action never waits for the network or disk.
void poll() noexcept {
    try {
        if(!init)setup();
        const auto now=GetTickCount64();
        if(child && now>=next){next=now+125;collect();}
        const auto cmd=command.exchange(-1);
        if(cmd>=0){handle(Action(cmd));return;}
        if(automaticChecked || child || !managed || !state.automatic || g_stats.startupPresents.load(std::memory_order_relaxed)<30 ||
           now-g_bootAttachTickMs<4000)return;
        automaticChecked=true;
        if(deferred>uint64_t(std::time(nullptr)))publish(Phase::Later);
        else if(state.phase==Phase::Idle)begin(L"auto");
    } catch (...) {automaticChecked=true;publish(Phase::Failed);}
}
} // namespace updates
