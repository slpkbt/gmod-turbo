#include "../src/surface_turbo.cpp"
#include <cassert>
TurboConfig g_cfg;
TurboStats g_stats;
void TurboLog(const char*, ...) {}

int main() {
    g_cfg.enable_surface_turbo=true;
    uint8_t data[13]{};
    auto skip=[&](int id=5,int filter=0,bool forced=false,int format=0,bool ex=false) {
        return ShouldSkipRgbaUpload(id,data+1,3,1,format,forced,filter,ex);
    };
    assert(!skip() && skip());
    data[12]=1;
    assert(!skip() && skip());
    assert(!skip(5,1) && !skip(5,1,true) && !skip(5,1));
    assert(!skip(5,1,false,0,true) && !skip(5,1,false,9,true));
    assert(!skip(5,1,false,0,true));
    assert(!skip(4101) && !skip() && skip());
    InvalidateRgbaId(5);
    assert(!skip() && skip());
    SurfaceTurbo_OnReset();
    assert(!skip() && skip());
    SurfaceTurbo_Shutdown();
    assert(!skip());
}
