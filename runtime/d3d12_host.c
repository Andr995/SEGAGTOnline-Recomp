/* Run the existing NV2A shaders through D3D11On12. DXGI presents on
 * the D3D12 direct queue. The presenter calls these under gpu_lock. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <dxgi1_4.h>
#include <d3d11on12.h>
#include <stdio.h>
#include "d3d12_host.h"

static ID3D11On12Device *bridge;
static ID3D12CommandQueue *queue;
static ID3D12Fence *drain, *guest;
static UINT64 serial;
static IDXGISwapChain3 *flip;
static ID3D11Resource *frames[2];
static ID3D11RenderTargetView *views[2];
static UINT index12;

HRESULT host12_start(UINT flags, ID3D11Device **dev, ID3D11DeviceContext **ctx) {
    HMODULE dll=LoadLibraryExW(L"d3d12.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D12_CREATE_DEVICE create=dll ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(dll,"D3D12CreateDevice") : NULL;
    PFN_D3D11ON12_CREATE_DEVICE wrap=(PFN_D3D11ON12_CREATE_DEVICE)GetProcAddress(GetModuleHandleW(L"d3d11.dll"),"D3D11On12CreateDevice");
    if (!create || !wrap) return E_NOINTERFACE;
    ID3D12Device *device=NULL;
    HRESULT hr=create(NULL,D3D_FEATURE_LEVEL_11_0,&IID_ID3D12Device,(void**)&device);
    if (FAILED(hr)) return hr;
    D3D12_COMMAND_QUEUE_DESC desc={.Type=D3D12_COMMAND_LIST_TYPE_DIRECT};
    hr=ID3D12Device_CreateCommandQueue(device,&desc,&IID_ID3D12CommandQueue,(void**)&queue);
    if (SUCCEEDED(hr)) hr=ID3D12Device_CreateFence(device,0,D3D12_FENCE_FLAG_NONE,&IID_ID3D12Fence,(void**)&drain);
    if (SUCCEEDED(hr)) hr=ID3D12Device_CreateFence(device,0,D3D12_FENCE_FLAG_NONE,&IID_ID3D12Fence,(void**)&guest);
    ID3D11Device *d=NULL;
    ID3D11DeviceContext *c=NULL;
    IUnknown *q=(IUnknown*)queue;
    D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0};
    if (SUCCEEDED(hr)) hr=wrap((IUnknown*)device,flags,levels,2,&q,1,0,&d,&c,NULL);
    if (SUCCEEDED(hr)) hr=ID3D11Device_QueryInterface(d,&IID_ID3D11On12Device,(void**)&bridge);
    ID3D12Device_Release(device);
    if (FAILED(hr)) {
        if (c) ID3D11DeviceContext_Release(c);
        if (d) ID3D11Device_Release(d);
        if (drain) ID3D12Fence_Release(drain);
        if (guest) ID3D12Fence_Release(guest);
        if (queue) ID3D12CommandQueue_Release(queue);
        queue=NULL;
        return hr;
    }
    *dev=d; *ctx=c;
    fprintf(stderr,"[host12] D3D12 direct queue, D3D11On12 scene renderer\n");
    return S_OK;
}

IUnknown *host12_queue(void) { return (IUnknown*)queue; }

HRESULT host12_signal(UINT64 value) {
    return ID3D12CommandQueue_Signal(queue,guest,value);
}
UINT64 host12_completed(UINT64 waitFor) {
    UINT64 seen=ID3D12Fence_GetCompletedValue(guest);
    if (seen<waitFor) {
        HRESULT hr=ID3D12Fence_SetEventOnCompletion(guest,waitFor,NULL);
        if (FAILED(hr)) fprintf(stderr,"[host12] fence wait failed (%#lx)\n",(unsigned long)hr);
        seen=ID3D12Fence_GetCompletedValue(guest);
    }
    return seen;
}

void host12_resize(ID3D11DeviceContext *ctx) {
    for (int i=0;i<2;i++) {
        if (views[i]) ID3D11RenderTargetView_Release(views[i]);
        if (frames[i]) ID3D11Resource_Release(frames[i]);
        views[i]=NULL; frames[i]=NULL;
    }
    ID3D11DeviceContext_Flush(ctx);
    if (SUCCEEDED(ID3D12CommandQueue_Signal(queue,drain,++serial)))
        ID3D12Fence_SetEventOnCompletion(drain,serial,NULL);
}

HRESULT host12_buffers(IDXGISwapChain *swap, ID3D11Device *dev, UINT *w, UINT *h) {
    DXGI_SWAP_CHAIN_DESC desc;
    HRESULT hr=IDXGISwapChain_GetDesc(swap,&desc);
    if (FAILED(hr)) return hr;
    if (!flip) hr=IDXGISwapChain_QueryInterface(swap,&IID_IDXGISwapChain3,(void**)&flip);
    if (FAILED(hr)) return hr;
    D3D11_RESOURCE_FLAGS flags={.BindFlags=D3D11_BIND_RENDER_TARGET};
    for (UINT i=0;i<2;i++) {
        ID3D12Resource *bb=NULL;
        hr=IDXGISwapChain_GetBuffer(swap,i,&IID_ID3D12Resource,(void**)&bb);
        if (FAILED(hr)) return hr;
        hr=ID3D11On12Device_CreateWrappedResource(bridge,(IUnknown*)bb,&flags,
            D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PRESENT,&IID_ID3D11Resource,(void**)&frames[i]);
        ID3D12Resource_Release(bb);
        if (FAILED(hr)) return hr;
        hr=ID3D11Device_CreateRenderTargetView(dev,frames[i],NULL,&views[i]);
        if (FAILED(hr)) return hr;
    }
    *w=desc.BufferDesc.Width; *h=desc.BufferDesc.Height;
    fprintf(stderr,"[host12] flip discard, two wrapped buffers %ux%u\n",*w,*h);
    return S_OK;
}

ID3D11RenderTargetView *host12_begin(void) {
    index12=IDXGISwapChain3_GetCurrentBackBufferIndex(flip);
    if (index12>=2 || !views[index12]) return NULL;
    ID3D11On12Device_AcquireWrappedResources(bridge,&frames[index12],1);
    return views[index12];
}

void host12_end(ID3D11DeviceContext *ctx) {
    ID3D11DeviceContext_OMSetRenderTargets(ctx,0,NULL,NULL);
    ID3D11On12Device_ReleaseWrappedResources(bridge,&frames[index12],1);
    ID3D11DeviceContext_Flush(ctx);
}
