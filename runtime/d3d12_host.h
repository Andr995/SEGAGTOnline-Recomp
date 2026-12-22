#pragma once
#include <d3d11.h>

HRESULT host12_start(UINT flags, ID3D11Device **dev, ID3D11DeviceContext **ctx);
IUnknown *host12_queue(void);
HRESULT host12_signal(UINT64 value);
UINT64 host12_completed(UINT64 waitFor);
HRESULT host12_buffers(IDXGISwapChain *swap, ID3D11Device *dev, UINT *w, UINT *h);
void host12_resize(ID3D11DeviceContext *ctx);
ID3D11RenderTargetView *host12_begin(void);
void host12_end(ID3D11DeviceContext *ctx);
