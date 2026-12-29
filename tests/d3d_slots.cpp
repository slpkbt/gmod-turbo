#define CINTERFACE
#include <d3d9.h>
#include <cstddef>
#define SLOT(method,index) static_assert(offsetof(IDirect3DDevice9Vtbl,method)==index*sizeof(void*))
SLOT(SetRenderTarget,37);
SLOT(SetViewport,47);
SLOT(SetTexture,65);
SLOT(SetFVF,89);
SLOT(SetVertexDeclaration,87);
SLOT(SetVertexShaderConstantF,94);
SLOT(SetVertexShaderConstantI,96);
SLOT(SetVertexShaderConstantB,98);
SLOT(SetPixelShaderConstantF,109);
SLOT(SetPixelShaderConstantI,111);
SLOT(SetPixelShaderConstantB,113);
int main(){}
