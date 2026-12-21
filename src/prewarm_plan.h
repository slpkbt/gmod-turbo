#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>
#include <cstring>
#include <string_view>
#include <array>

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
    Priority out;
    if (!data || n<25 || n>size || prefix>size || memcmp(data,"GMAD",4) || data[4]!=3) return {};
    size_t at=21;
    auto string=[&](std::string_view& v) {
        const char* p=reinterpret_cast<const char*>(data+at);
        auto end=static_cast<const char*>(memchr(p,0,n-at));
        if (!end) return false;
        v={p,size_t(end-p)};
        at+=v.size()+1;
        return true;
    };
    std::string_view name;
    do { if (!string(name)) return {}; } while (!name.empty());
    for (int i=0;i<3;++i) if (!string(name)) return {};
    if (n-at<4) return {};
    at+=4;
    const size_t start=at;
    uint64_t payload=0;
    // First locate the payload, then score the page containing each entry.
    for (int pass=0;pass<2;++pass) {
        at=start;
        uint64_t offset=payload;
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
            // A cached map may live anywhere in the archive. Use offsets
            // only. Archive names are never converted into external paths.
            if (pass && bytes>out.mapBytes && name.starts_with("maps/") && name.ends_with(".bsp")) {
                out.mapOffset=offset;
                out.mapBytes=bytes;
            }
            if (pass && bytes && offset>=prefix && offset<512*MiB) {
                auto& score=out.scores[(offset-prefix)/(8*MiB)];
                if (name.ends_with(".png") || name.ends_with(".vmt") || name.ends_with(".jpg")) score+=4;
                else if (name.ends_with(".mdl") || name.ends_with(".vtf")) ++score;
            }
            offset+=bytes;
        }
        if (at>size || (!pass && offset>size-at)) return {};
        payload=at;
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
    for (size_t i=0;i<hints.size() && i<sizes.size();++i) {
        const auto& h=hints[i];
        if (!h.valid || h.mapBytes) continue;
        for (size_t j=0;j<h.scores.size();++j) {
            auto offset=prefix+j*8*MiB;
            if (offset>=sizes[i]) break;
            if (h.scores[j]) jobs.push_back({i,offset,std::min<uint64_t>(8*MiB,sizes[i]-offset)});
        }
    }
    firstAssets(jobs,0,hints,prefix);
    size_t n=0;
    for (auto& job:jobs) {
        if (!budget) break;
        job.bytes=std::min(job.bytes,budget);
        budget-=job.bytes;
        ++n;
    }
    jobs.resize(n);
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
