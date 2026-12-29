#include "../src/surface_turbo.cpp"
#include <cassert>
#include <string>
#include <thread>
#include <vector>
TurboConfig g_cfg;
TurboStats g_stats;
void TurboLog(const char*, ...) {}


static unsigned measured, chars, applied, writes;
static int revision;
static bool allowGlyph=true;
static bool setFont(void*,uint32_t,const char*,int,int,int,int,int,int,int) {
    ++applied;
    ++revision;
    return allowGlyph;
}
static int charWidth(void*,uint32_t font,int ch) {
    ++chars;
    return revision+font+ch;
}
static void textSize(void*,uint32_t font,const wchar_t* label,int& wide,int& tall) {
    ++measured;
    wide=int(font)+revision;
    tall=0;
    while (label && *label) { wide+=*label++; ++tall; }
}
static void writeTexture(void*,int,const uint8_t*,int,int,int,bool) { ++writes; }
static bool deleteTexture(void*,int id) { return id==5; }

static void checkLabels() {
    g_cfg.enable_font_dedup=true;
    g_cfg.preset=TurboPreset::Quality;
    g_origSetFontGlyphSet=setFont;
    g_origGetTextSize=textSize;
    g_origGetCharacterWidth=charWidth;
    auto apply=[](int weight=400) {
        return Hook_SetFontGlyphSet(nullptr,7,"Arial",13,weight,0,0,1,0,127);
    };
    auto width=[](const wchar_t* text,uint32_t font=7) {
        int w,h;
        Hook_GetTextSize(nullptr,font,text,w,h);
        int expected=revision+font;
        int length=0;
        while (text && *text) { expected+=*text++; ++length; }
        assert(expected==w && length==h);
    };
    auto ch=[] {
        assert(Hook_GetCharacterWidth(nullptr,7,1024)==revision+1031);
    };
    assert(apply() && apply() && applied==1);
    ch(); ch();
    width(L"Тест 1"); width(L"Тест 1");
    assert(measured==1 && chars==1);
    assert(apply(700) && applied==2);
    width(L"Тест 1"); ch();
    assert(measured==2 && chars==2);
    allowGlyph=false;
    assert(!apply() && applied==3);
    allowGlyph=true;
    assert(apply(700) && applied==4);
    g_cfg.enable_font_dedup=false;
    assert(apply() && applied==5);
    g_cfg.enable_font_dedup=true;
    assert(apply(700) && applied==6);
    SurfaceTurbo_OnReset();
    assert(apply(700) && applied==7);
    width(L"Тест 1"); ch();
    assert(measured==3 && chars==3);
    std::thread outside([&] {
        width(L"Тест 1"); ch();
        assert(apply(700));
    });
    outside.join();
    assert(measured==4 && chars==4 && applied==8);
    width(L"Тест 1"); ch();
    assert(measured==5 && chars==5);
    assert(apply(700) && applied==9);
    g_cfg.enable_surface_turbo=false;
    width(L"Тест 1"); width(L"Тест 1");
    g_cfg.enable_surface_turbo=true;
    width(nullptr); width(L""); width(L"Тест 1",0);
    assert(measured==10);
    // Place each terminator before an inaccessible page to catch any
    // accidental over-read by the block hash or its tail handling.
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    auto start=static_cast<uint8_t*>(VirtualAlloc(nullptr,2*info.dwPageSize,MEM_RESERVE,PAGE_NOACCESS));
    assert(start && VirtualAlloc(start,info.dwPageSize,MEM_COMMIT,PAGE_READWRITE));
    auto end=reinterpret_cast<wchar_t*>(start+info.dwPageSize);
    for (unsigned len=1; len<=512; ++len) {
        auto* label=end-1-len;
        std::fill_n(label,len,L'Ж');
        label[len]=0;
        const unsigned before=measured;
        width(label); width(label);
        assert(measured==before+(len>128 ? 2u : 1u));
        ++label[len/2];
        width(label);
    }
    assert(VirtualFree(start,0,MEM_RELEASE));
    uint8_t a[302]{},b[302]{};
    for (size_t n=0;n<=300;++n) {
        assert(EqualBytes(a+1,b,n));
        for (size_t i=0;i<n;++i) {
            b[i]=1;
            assert(!EqualBytes(a+1,b,n));
            b[i]=0;
        }
    }
}

int main() {
    g_cfg.enable_surface_turbo=true;
    checkLabels();
    uint8_t data[13]{};
    auto skip=[&](int id=5,int filter=0,bool forced=false,int format=0,bool ex=false) {
        return ShouldSkipRgbaUpload(id,data+1,3,1,format,forced,filter,ex);
    };
    assert(!skip() && !skip()); // Quality always forwards uploads.
    g_cfg.preset=TurboPreset::Balanced;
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
    g_cfg.preset=TurboPreset::Quality;
    assert(!skip());
    g_cfg.preset=TurboPreset::Balanced;
    assert(!skip() && skip());
    g_cfg.enable_surface_turbo=false;
    assert(!skip());
    g_cfg.enable_surface_turbo=true;
    assert(!skip() && skip());
    assert(!ShouldSkipRgbaUpload(5,data,0,0,0,false,0,false));
    assert(!ShouldSkipRgbaUpload(5,data,-2,1,0,false,0,false));
    assert(!ShouldSkipRgbaUpload(5,data,4096,4096,0,false,0,false));
    assert(!ShouldSkipRgbaUpload(5,nullptr,3,1,0,false,0,false));
    assert(!skip() && skip());
    std::thread other([&] { assert(!skip()); });
    other.join();
    assert(!skip() && skip());

    std::vector<uint8_t> image(sizeof(g_rgbaBytes)+1);
    auto large=[&] {return ShouldSkipRgbaUpload(25,image.data()+1,1024,1024,12,false,0,true);};
    assert(!large() && large());
    // Overwrite only one arena page. Even if all bytes happen to match
    // the next input, the original texture cannot be skipped.
    assert(!skip() && skip());
    std::memcpy(image.data()+1+5*kRgbaPage,data+1,12);
    assert(!large() && large());
    ++image[120043];
    assert(!large() && large());
    ++image.back();
    assert(!large() && large());

    g_origDrawSetTextureRGBA=writeTexture;
    g_origDeleteTextureByID=deleteTexture;
    auto write=[&] { Hook_DrawSetTextureRGBA(nullptr,5,data,3,1,0,false); };
    g_uploadReady=false;
    write(); write();
    assert(writes==2);
    g_uploadReady=true;
    write(); write();
    assert(writes==3);
    assert(Hook_DeleteTextureByID(nullptr,5));
    assert(!Hook_DeleteTextureByID(nullptr,17));
    write(); write();
    assert(writes==4);
    g_cfg.preset=TurboPreset::Quality;
    write(); write();
    assert(writes==6);
    g_cfg.preset=TurboPreset::Balanced;
    SurfaceTurbo_Shutdown();
    assert(!skip());
    puts("Surface labels, fonts, generations, foreign calls, RGBA and fallback passed");
}
