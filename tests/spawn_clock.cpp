#include "../src/spawn_clock.h"
#include <cassert>
int main() {
    spawn::Clock c;
    assert(!c.split(1,10,0).first);
    assert(!c.split(10,20,550).first);
    auto a=c.split(20,593,550);
    assert(a.first && a.loading==530 && a.play==43);
    auto b=c.split(593,610,550);
    assert(!b.first && b.play==17 && !b.loading);
    assert(!c.split(610,620,0).first);
    auto reconnect=c.split(620,1200,627);
    assert(reconnect.first && reconnect.play==573 && reconnect.loading==7);
    auto late=c.split(1500,1510,1499);
    assert(late.first && !late.loading && late.play==10);
}
