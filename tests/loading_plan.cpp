#undef NDEBUG
#include "../src/prewarm_plan.h"
#include <random>
#include <cassert>
#include <cstdio>
using namespace prewarm;

int main() {
    std::mt19937 rng(67291);
    for (size_t n=0;n<500;++n) {
        std::vector<Priority> hints(rng()%130);
        std::vector<uint64_t> sizes;
        std::vector<Range> reference;
        auto prefix=n%2?4*MiB:MiB/4;
        uint64_t left=(rng()%1024)*MiB + (n%3?rng()%MiB:0);
        for (size_t i=0;i<hints.size();++i) {
            auto& h=hints[i];
            h.valid=(rng()%6)!=0;
            if (rng()%19==0) h.mapBytes=1;
            sizes.push_back((rng()%680)*MiB+(rng()%MiB));
            for (size_t j=0;j<h.scores.size();++j) {
                const auto offset=prefix+j*8*MiB;
                h.scores[j]=rng()%8;
                if (!h.valid || h.mapBytes || !h.scores[j] || offset>=sizes.back()) continue;
                reference.push_back({i,offset,std::min<uint64_t>(8*MiB,sizes.back()-offset)});
            }
        }
        firstAssets(reference,0,hints,prefix);
        auto actual=earlyAssets(hints,sizes,left,prefix);
        size_t k=0;
        for (auto r:reference) {
            if (!left) break;
            r.bytes=std::min(left,r.bytes);
            left-=r.bytes;
            assert(k<actual.size());
            auto a=actual[k++];
            assert(a.index==r.index && a.bytes==r.bytes && a.offset==r.offset);
        }
        assert(k==actual.size());
    }
    puts("500 Workshop plans match full stable sort, including ties and partial tails");
}
