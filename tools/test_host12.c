/* Run on Windows with a hardware adapter, in a hidden window. */
#include "../runtime/d3d12_host.c"
#define TEST(call) do { HRESULT hr_=(call); if (FAILED(hr_)) { \
    fprintf(stderr,"line %d failed (%#lx)\n",__LINE__,(unsigned long)hr_); return 1; } } while(0)

int main(void) {
    HWND wnd=CreateWindowExW(0,L"STATIC",L"DX12 smoke",WS_OVERLAPPEDWINDOW,
        0,0,640,480,NULL,NULL,GetModuleHandleW(NULL),NULL);
    if (!wnd) return 2;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    // Keep the D3D11 import present just like the normal executable.
    if (!GetModuleHandleW(L"d3d11.dll")) LoadLibraryExW(L"d3d11.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    TEST(host12_start(D3D11_CREATE_DEVICE_BGRA_SUPPORT,&dev,&ctx));
    IDXGIFactory1 *factory;
    TEST(CreateDXGIFactory1(&IID_IDXGIFactory1,(void**)&factory));
    DXGI_SWAP_CHAIN_DESC desc={.BufferCount=2,.Windowed=TRUE,.OutputWindow=wnd,
        .BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT|DXGI_USAGE_SHADER_INPUT,
        .SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD,.SampleDesc={1,0}};
    desc.BufferDesc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferDesc.Width=640; desc.BufferDesc.Height=480;
    IDXGISwapChain *swap;
    TEST(IDXGIFactory1_CreateSwapChain(factory,host12_queue(),&desc,&swap));
    UINT sizes[][2]={{640,480},{1920,1080},{1280,720},{1920,1080}};
    for (int i=0;i<4;i++) {
        UINT w,h;
        if (i) TEST(IDXGISwapChain_ResizeBuffers(swap,0,sizes[i][0],sizes[i][1],DXGI_FORMAT_UNKNOWN,0));
        TEST(host12_buffers(swap,dev,&w,&h));
        if (w!=sizes[i][0] || h!=sizes[i][1]) return 3;
        for (int j=0;j<6;j++) {
            ID3D11RenderTargetView *v=host12_begin();
            if (!v) return 4;
            float clear[4]={0,.2f*j,0,1};
            ID3D11DeviceContext_ClearRenderTargetView(ctx,v,clear);
            host12_end(ctx);
            UINT64 seq=i*6+j+1;
            TEST(host12_signal(seq));
            if (host12_completed(seq)!=seq) return 5;
            TEST(IDXGISwapChain_Present(swap,0,0));
        }
        host12_resize(ctx);
        TEST(ID3D11Device_GetDeviceRemovedReason(dev));
    }
    puts("D3D12 present and resize passed");
    return 0;
}
