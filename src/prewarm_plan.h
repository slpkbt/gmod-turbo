#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace prewarm {
constexpr uint64_t MiB = 1024ULL * 1024;
struct Range { size_t index; uint64_t offset, bytes; };

// Give every archive a first pass before scheduling large payloads.
// Generate disjoint ranges up front so parallel reads cannot overspend.
inline std::vector<Range> plan(const std::vector<uint64_t>& sizes,uint64_t budget) {
    std::vector<Range> ranges;
    if (!budget || sizes.empty()) return ranges;
    const auto first = std::min<uint64_t>(4*MiB,std::max<uint64_t>(1,budget/sizes.size()));
    for (uint64_t offset=0; budget && offset<512*MiB;) {
        bool found=false;
        const uint64_t step=offset==0 ? first : 8*MiB;
        for (size_t i=0;i<sizes.size() && budget;++i) {
            auto end=std::min<uint64_t>(sizes[i],512*MiB);
            if (end<=offset) continue;
            found=true;
            auto n=std::min({step,end-offset,budget});
            ranges.push_back({i,offset,n});
            budget-=n;
        }
        if (!found) break;
        offset+=step;
    }
    return ranges;
}
}
