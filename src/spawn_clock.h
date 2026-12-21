#pragma once
#include <cstdint>

namespace spawn {
struct Interval {
    int64_t loading, play;
    bool first;
};
struct Clock {
    int64_t seen=0;
    Interval split(int64_t previous,int64_t now,int64_t world) {
        if (!world || now<world) return {now-previous,0,false};
        const bool first=seen!=world;
        seen=world;
        const auto boundary=world>previous ? world : previous;
        return {boundary-previous,now-boundary,first};
    }
};
}
