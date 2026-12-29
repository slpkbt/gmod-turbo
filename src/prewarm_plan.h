#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>
#include <cstring>
#include <string_view>
#include <array>
#include <memory>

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

// Inspect only the directory bytes already fetched by a worker. Names never
// become filesystem paths. Invalid or incomplete directories keep sequential I/O.
struct Priority {
    std::array<uint32_t,64> scores{};
    uint64_t mapOffset=0,mapBytes=0;
    bool valid=false;
};
inline Priority inspect(const uint8_t* data,size_t n,uint64_t size,uint64_t prefix) {
    using namespace std::string_view_literals;
    Priority out;
    if (!data || n<25 || n>size || prefix>size || memcmp(data,"GMAD",4) || data[4]!=3) return {};
    size_t at=21;
    auto string=[&](std::string_view& v) {
        const char* p=reinterpret_cast<const char*>(data+at);
        const auto end=std::string_view(p,n-at).find('\0');
        if (end==std::string_view::npos) return false;
        v={p,end};
        at+=v.size()+1;
        return true;
    };
    std::string_view name;
    do { if (!string(name)) return {}; } while (!name.empty());
    for (int i=0;i<3;++i) if (!string(name)) return {};
    if (n-at<4) return {};
    at+=4;
    // Directory length is not known until the terminator. Retain relative
    // offsets, then translate once. Re-reading names dominates large GMAs.
    struct Asset { uint32_t offset,weight; };
    Asset local[128];
    auto* assets=local;
    std::unique_ptr<Asset[]> spill;
    size_t count=0;
    uint64_t offset=0;
    for (unsigned id=1;;++id) {
        if (n-at<4) return {};
        uint32_t number;
        memcpy(&number,data+at,4);
        at+=4;
        if (!number) break;
        if (number!=id || !string(name) || n-at<12) return {};
        uint64_t bytes;
        memcpy(&bytes,data+at,8);
        at+=12;
        if (bytes>size-offset) return {};
        if (bytes>out.mapBytes && name.starts_with("maps/"sv) && name.ends_with(".bsp"sv)) {
            out.mapOffset=offset;
            out.mapBytes=bytes;
        }
        if (bytes && offset<512*MiB && offset+n>=prefix) {
            uint32_t weight=0;
            if (name.ends_with(".png"sv) || name.ends_with(".vmt"sv) || name.ends_with(".jpg"sv)) weight=4;
            else if (name.ends_with(".mdl"sv) || name.ends_with(".vtf"sv)) weight=1;
            if (weight) {
                if (count==std::size(local)) {
                    // Each record takes at least 4+1+8+4 bytes. The worker
                    // reads <=512 KiB. On allocation failure use linear I/O.
                    spill.reset(new(std::nothrow) Asset[n/17]);
                    if (!spill) return {};
                    assets=spill.get();
                    std::copy_n(local,count,assets);
                }
                assets[count++]={uint32_t(offset),weight};
            }
        }
        offset+=bytes;
    }
    if (at>size || offset>size-at) return {};
    if (out.mapBytes) out.mapOffset+=at;
    for (size_t i=0;i<count;++i) {
        const uint64_t start=at+assets[i].offset;
        if (start>=prefix && start<512*MiB)
            out.scores[(start-prefix)/(8*MiB)]+=assets[i].weight;
    }
    out.valid=true;
    return out;
}

// Reorder only disjoint jobs, never mounts. A large number of small
// material/model entries in a range is a better early target than audio.
inline void firstAssets(std::vector<Range>& jobs,size_t begin,
                        const std::vector<Priority>& hints,uint64_t prefix) {
    if (begin>=jobs.size()) return;
    auto rank=[&](const Range& job)->uint32_t {
        if (job.index>=hints.size() || job.offset<prefix) return 0;
        const auto& hint=hints[job.index];
        auto block=(job.offset-prefix)/(8*MiB);
        return hint.valid && block<hint.scores.size() ? hint.scores[block] : 0;
    };
    std::stable_sort(jobs.begin()+begin,jobs.end(),[&](auto a,auto b){return rank(a)>rank(b);});
}

inline std::vector<Range> earlyAssets(const std::vector<Priority>& hints,
                                      const std::vector<uint64_t>& sizes,uint64_t budget,
                                      uint64_t prefix=256*1024) {
    std::vector<Range> jobs;
    if (!budget) return jobs;
    constexpr uint64_t step=8*MiB;
    // Every archive contributes at most one short tail. Keep enough whole
    // blocks to fill the budget even if all of those tails rank first.
    struct Candidate { uint32_t score; size_t rank; };
    std::vector<Candidate> candidates;
    const size_t count=std::min(hints.size(),sizes.size());
    candidates.reserve(count*4);
    uint64_t limit=budget/step+(budget%step!=0);
    for (size_t i=0;i<count;++i) {
        const auto& h=hints[i];
        if (!h.valid || h.mapBytes) continue;
        for (size_t j=0;j<h.scores.size();++j) {
            const auto offset=prefix+j*step;
            if (offset>=sizes[i]) break;
            if (!h.scores[j]) continue;
            candidates.push_back({h.scores[j],i*h.scores.size()+j});
            if (sizes[i]-offset<step) ++limit;
        }
    }
    // Tie-break on original order to reproduce firstAssets' stable sort.
    auto earlier=[](const Candidate& a,const Candidate& b) {
        return a.score!=b.score ? a.score>b.score : a.rank<b.rank;
    };
    if (limit<candidates.size()) {
        std::nth_element(candidates.begin(),candidates.begin()+limit,candidates.end(),earlier);
        candidates.resize(limit);
    }
    std::sort(candidates.begin(),candidates.end(),earlier);
    jobs.reserve(candidates.size());
    for (const auto& choice:candidates) {
        if (!budget) break;
        constexpr auto blocks=Priority{}.scores.size();
        const auto i=choice.rank/blocks;
        const auto offset=prefix+(choice.rank%blocks)*step;
        const auto bytes=std::min({step,budget,sizes[i]-offset});
        jobs.push_back({i,offset,bytes});
        budget-=bytes;
    }
    return jobs;
}

// Only background page requests are reusable. This never answers engine
// file queries, skips an archive mount or replaces a validation step.
inline uint64_t earlyBudget(uint64_t freeBytes,uint64_t remaining) {
    return remaining+(freeBytes>=8192*MiB ? 512*MiB : freeBytes>=4096*MiB ? 128*MiB : 0);
}
struct WarmBlock {
    uint64_t generation,size,offset,bytes;
    bool covers(uint64_t gen,uint64_t length,const Range& r) const {
        return gen==generation && length==size && r.offset==offset && r.bytes<=bytes;
    }
};

// Substitute only full blocks. Preserve each archive's prefix, partial
// tail, total budget and at least the first half of its sequential payload.
inline size_t prioritize(std::vector<Range>& ranges,const std::vector<uint64_t>& sizes,
                         const std::vector<Priority>& hints) {
    struct State { uint64_t prefix=0,end=0; uint64_t used=0; };
    std::vector<State> states(sizes.size());
    for (auto r:ranges) {
        auto& st=states[r.index];
        if (!r.offset) st.prefix=r.bytes;
        st.end=r.offset+r.bytes;
    }
    size_t changed=0;
    for (auto& r:ranges) {
        auto& st=states[r.index];
        auto& h=hints[r.index];
        constexpr uint64_t step=8*MiB;
        if (!h.valid || !r.offset || r.bytes!=step || r.offset<st.prefix+(st.end-st.prefix)/2) continue;
        unsigned best=unsigned((r.offset-st.prefix)/step);
        for (unsigned i=unsigned((st.end-st.prefix+step-1)/step);i<64;++i) {
            if (st.prefix+(i+1)*step>std::min<uint64_t>(sizes[r.index],512*MiB)) break;
            if (h.scores[i]>h.scores[best] && !(st.used & (1ULL<<i))) best=i;
        }
        const auto pos=st.prefix+best*step;
        if (pos!=r.offset) {
            r.offset=pos;
            ++changed;
            st.used|=1ULL<<best;
        }
    }
    return changed;
}
}
