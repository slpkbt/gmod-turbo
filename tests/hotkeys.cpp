#include "../src/hotkeys.h"
#include <cassert>
int main() {
    using namespace hotkeys;
    Latch key;
    key.edge(Menu,false);
    key.edge(Reload,true);
    assert(key.take()==Menu && key.take()==None);
    key.edge(Profile,true);
    assert(key.take()==None);
    assert(choose(false,false,false)==Menu);
    assert(choose(true,true,false)==Hud);
    assert(choose(false,true,false)==Reload);
    assert(choose(true,true,true)==Profile);
}
