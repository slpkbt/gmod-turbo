#include <windows.h>
#include <d3d9.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#define SUCCEED(expr) do { HRESULT hr=(expr); if (FAILED(hr)) {fprintf(stderr,"%s: %08lx\n",#expr,hr); return 1;} } while(0)
int main(int argc,char** args) {
    assert(argc==2 || argc==3);
    auto m=LoadLibraryA(args[1]); assert(m);
    auto create=reinterpret_cast<decltype(&Direct3DCreate9)>(GetProcAddress(m,"Direct3DCreate9"));
    assert(create);
    IDirect3D9* api=nullptr;
    if (argc==3) {
        auto ex=reinterpret_cast<decltype(&Direct3DCreate9Ex)>(GetProcAddress(m,"Direct3DCreate9Ex"));
        assert(ex);
        IDirect3D9Ex* instance=nullptr;
        SUCCEED(ex(D3D_SDK_VERSION,&instance));
        api=instance;
    } else api=create(D3D_SDK_VERSION);
    assert(api);
    HWND win=CreateWindowW(L"STATIC",L"D3D9 test",WS_POPUP,0,0,640,480,nullptr,nullptr,GetModuleHandle(nullptr),nullptr);
    assert(win);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed=TRUE; pp.hDeviceWindow=win; pp.SwapEffect=D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth=640; pp.BackBufferHeight=480;
    IDirect3DDevice9* d=nullptr;
    SUCCEED(api->CreateDevice(0,D3DDEVTYPE_HAL,win,D3DCREATE_HARDWARE_VERTEXPROCESSING,&pp,&d));
    for(int j=0;j<4;++j) {
        int data[4]={1,2,3,4}, read[4]={};
        data[j]+=50;
        SUCCEED(d->SetPixelShaderConstantI(0,data,1));
        SUCCEED(d->GetPixelShaderConstantI(0,read,1));
        assert(!memcmp(read,data,sizeof(data)));
        SUCCEED(d->SetVertexShaderConstantI(0,data,1));
        SUCCEED(d->GetVertexShaderConstantI(0,read,1));
        assert(!memcmp(read,data,sizeof(data)));
        BOOL flag=j%2,b=!flag;
        SUCCEED(d->SetPixelShaderConstantB(5,&flag,1));
        SUCCEED(d->GetPixelShaderConstantB(5,&b,1)); assert(!!b==!!flag);
        SUCCEED(d->SetVertexShaderConstantB(5,&flag,1));
        SUCCEED(d->GetVertexShaderConstantB(5,&b,1)); assert(!!b==!!flag);
    }
    D3DVERTEXELEMENT9 elements[]={{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},D3DDECL_END()};
    IDirect3DVertexDeclaration9 *decl=nullptr,*got=nullptr;
    SUCCEED(d->CreateVertexDeclaration(elements,&decl));
    constexpr DWORD fvf=D3DFVF_XYZ|D3DFVF_DIFFUSE;
    for(int i=0;i<4;++i) {
        SUCCEED(d->SetFVF(fvf));
        DWORD actual=0;
        SUCCEED(d->GetFVF(&actual)); assert(actual==fvf);
        SUCCEED(d->SetVertexDeclaration(decl));
        SUCCEED(d->GetVertexDeclaration(&got)); assert(got==decl);
        got->Release();
    }
    decl->Release();
    IDirect3DStateBlock9* saved=nullptr;
    SUCCEED(d->SetRenderState(D3DRS_FOGENABLE,FALSE));
    SUCCEED(d->CreateStateBlock(D3DSBT_ALL,&saved));
    SUCCEED(d->SetRenderState(D3DRS_FOGENABLE,TRUE));
    SUCCEED(saved->Apply());
    SUCCEED(d->SetRenderState(D3DRS_FOGENABLE,TRUE));
    DWORD fog=0;
    SUCCEED(d->GetRenderState(D3DRS_FOGENABLE,&fog)); assert(fog==TRUE);
    saved->Release();
    SUCCEED(d->Reset(&pp));
    d->Release(); api->Release(); DestroyWindow(win);
    puts("OK D3D9 int4/BOOL, FVF/declaration, state block and Reset");
}
