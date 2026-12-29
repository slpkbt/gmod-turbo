#include "../src/gc_pacing.h"
#include <cassert>
int main() {
    GcPacing p;
    int a, b;
    for (int i = 0; i < 1000; ++i) assert(!p.sample(&a, 1024, true, 450).steps);
    assert(!p.sample(&a, 1055, true, 450).steps);
    auto low = p.sample(&a, 1056, true, 450);
    assert(low.steps == 1 && low.us == 90);
    assert(!p.sample(&a, 1075, true, 450).steps);
    assert(!p.sample(&a, 1024, true, 450).steps);
    assert(!p.sample(&a, 1044, true, 450).steps);
    assert(!p.sample(&b, 4096, true, 450).steps);
    auto routine = p.sample(&b, 4352, true, 450);
    assert(routine.steps == 4 && routine.us == 110);
    for (int i=2; i<32; ++i) assert(p.sample(&b,4096+i*256,true,450).steps==4);
    auto high = p.sample(&b, 12288, true, 450);
    assert(high.steps == 16 && high.kb == 16 && high.us == 450);
    auto slow = p.sample(&b, 12544, false, 450);
    assert(slow.steps == 2 && slow.kb == 8 && slow.us == 150);
    assert(!p.sample(&b,4096,true,450).steps);
    assert(p.sample(&b,6144,true,450).steps==16);
    assert(p.sample(&b, -1, true, 9999).us == 1200);
    assert(p.sample(&b,-1,true,50).us==50 && p.sample(&b,-1,false,50).us==50);
    assert(!p.sample(nullptr, 0, true, 450).steps);
}
