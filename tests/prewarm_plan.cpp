#include "../src/prewarm_plan.h"
#include <cassert>
int main() {
    using namespace prewarm;
    assert(plan({},MiB).empty());
    assert(plan({0,0},MiB).empty());
    assert(plan({MiB},0).empty());
    std::vector<uint64_t> sizes(66,900*MiB);
    sizes[3]=333;
    sizes[14]=0;
    sizes[65]=MiB;
    for(auto limit:{256*MiB,2048*MiB,65536*MiB}) {
        auto ranges=plan(sizes,limit);
        std::vector<uint64_t> read(sizes.size());
        uint64_t sum=0;
        for(auto r:ranges) {
            assert(r.index<sizes.size() && r.bytes && r.offset==read[r.index]);
            if(r.offset) assert(read.back()==MiB);
            read[r.index]+=r.bytes;
            assert(read[r.index]<=sizes[r.index] && read[r.index]<=512*MiB);
            sum+=r.bytes;
        }
        assert(sum==std::min<uint64_t>(limit,63*512*MiB+333+MiB));
    }
}
