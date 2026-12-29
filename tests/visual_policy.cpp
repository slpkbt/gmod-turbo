#include "../src/visual_policy.h"
#include <cassert>
#include <map>

int main() {
    using namespace visuals;
    std::map<std::string,int> vars;
    for (auto& rule:rules) vars[rule.name]=100+int(vars.size());
    auto initial=vars;
    int calls=0;
    auto read=[&](const char* n,int& out){++calls;out=vars.at(n);return true;};
    auto write=[&](const char* n,int v){++calls;vars.at(n)=v;};
    Overrides o;
    o.update(TurboPreset::Quality,true,read,write);
    assert(!calls && vars==initial);
    for (auto p:{TurboPreset::MaxFPS,TurboPreset::Balanced,TurboPreset::Extreme,TurboPreset::Custom}) {
        o.update(p,true,read,write);
        assert(vars["r_3dsky"]==0);
        o.update(TurboPreset::Quality,false,read,write);
        assert(vars==initial);
    }
    o.update(TurboPreset::Extreme,false,read,write);
    o.update(TurboPreset::Balanced,false,read,write);
    assert(vars["r_teeth"]==initial["r_teeth"] && vars["r_shadowmaxrendered"]==12);
    vars["r_shadowmaxrendered"]=57;
    o.update(TurboPreset::Quality,false,read,write);
    initial["r_shadowmaxrendered"]=57;
    assert(vars==initial);
    puts("PASS Quality, legacy, custom, restoration, external value preserved");
}
