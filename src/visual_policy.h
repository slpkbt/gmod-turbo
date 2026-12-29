#pragma once
#include "config.h"
#include <climits>
#include <iterator>

// Engine-main-thread only. An absent entry never forces a guessed "default".
// Releasing an override must not undo a subsequent user or game change.
namespace visuals {
constexpr int keep=INT_MIN;
struct Rule { const char* name; int balanced, performance, extreme; };
inline constexpr Rule rules[]={
    {"r_shadowrendertotexture",0,0,0}, {"r_shadowmaxrendered",12,8,0},
    {"r_drawmodeldecals",0,0,0}, {"r_maxmodeldecal",keep,0,0},
    {"r_teeth",keep,0,0}, {"r_eyes",keep,0,0}, {"r_flex",keep,0,0},
    {"r_WaterDrawReflection",keep,0,0}, {"r_WaterDrawRefraction",keep,0,0},
    {"cl_ejectbrass",keep,0,0}, {"muzzleflash_light",keep,0,0},
    {"r_dynamic",keep,keep,0}, {"r_maxdlights",16,4,0},
    {"r_worldlights",keep,2,1}, {"r_lod",keep,keep,2},
    {"cl_ragdoll_collide",keep,keep,0}, {"r_decals",keep,keep,32},
    {"mp_decals",keep,keep,32}, {"r_drawdetailprops",keep,keep,0},
    {"r_3dsky",keep,keep,0}
};
struct Overrides {
    struct State { int prior=0, applied=keep; };
    State state[std::size(rules)]{};
    template<class Get,class Set>
    void update(TurboPreset p,bool disableSky,Get get,Set set) {
        for (size_t i=0;i<std::size(rules);++i) {
            const Rule& rule=rules[i];
            int desired=keep;
            switch (p) {
                case TurboPreset::Balanced: desired=rule.balanced; break;
                case TurboPreset::MaxFPS: desired=rule.performance; break;
                case TurboPreset::Extreme: desired=rule.extreme; break;
                default: break;
            }
            if (p!=TurboPreset::Quality && disableSky && i+1==std::size(rules)) desired=0;
            auto& s=state[i];
            if (desired==keep && s.applied==keep) continue;
            int now;
            if (!get(rule.name,now)) continue;
            if (desired==keep) {
                if (now==s.applied && now!=s.prior) set(rule.name,s.prior);
                s={};
            } else {
                if (s.applied==keep || now!=s.applied) s.prior=now;
                if (now!=desired) set(rule.name,desired);
                s.applied=desired;
            }
        }
    }
};
}
