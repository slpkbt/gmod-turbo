// Factory contract fixture. No adapter or driver mutation.
#include <windows.h>
#include <d3d9.h>
extern "C" __declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT) {
    return nullptr;
}
extern "C" __declspec(dllexport) HRESULT WINAPI Direct3DCreate9Ex(UINT, IDirect3D9Ex** out) {
    if(out) *out=nullptr;
    return D3DERR_NOTAVAILABLE;
}
