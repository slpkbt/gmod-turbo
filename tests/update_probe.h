// Compiled only into a local prerelease with a dedicated loopback trust key.
// Dispatch through the real F11 control path after observing the rendered toast.
#include "overlay_probe.h"
bool TurboMenu_LabAction(updates::Action action);
namespace update_probe {
inline void tick(IDirect3DDevice9* device) {
    using namespace updates;
    static int step=0;
    static uint64_t next=0;
    static char plan[32]{};
    auto now=GetTickCount64();
    if(now<next || step==5)return;
    next=now+125;
    if(!plan[0]){
        GetEnvironmentVariableA("TURBO_LAB_CHOICE",plan,sizeof plan);
        if(!plan[0]){step=5;return;}
    }
    auto v=view();
    if(step==0 && v.phase==Phase::Available && notify()){
        step=1;next=now+600;
    } else if(step==1){
        auto ok=lab::capture(device,"lab-offer");
        TurboLog("[UpdateLab] toast=%d notified=%d from=%s offer=%s size=%llu",int(ok),int(notify()),v.current,v.version,(unsigned long long)v.size);
        TurboMenu_Toggle();step=2;next=now+500;
    } else if(step==2){
        bool ok=lab::capture(device,"lab-update");
        auto action=!strcmp(plan,"later") ? Action::Later : !strcmp(plan,"skip") ? Action::Skip : Action::Download;
        bool accepted=TurboMenu_LabAction(action);
        TurboLog("[UpdateLab] details=%d choice=%s accepted=%d",int(ok),plan,int(accepted));
        step=(action==Action::Download && accepted)?3:5;
    } else if(step==3 && v.phase==Phase::Ready) {
        step=4;next=now+400;
    } else if(step==4) {
        bool ok=lab::capture(device,"lab-ready");
        auto action=!strcmp(plan,"cancel")?Action::Cancel:Action::AfterExit;
        bool accepted=TurboMenu_LabAction(action);
        TurboLog("[UpdateLab] ready=%d choice=%s accepted=%d",int(ok),plan,int(accepted));
        step=5;
    }
}
}
