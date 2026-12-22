#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include "../runtime/d3d12_host.h"
#include "../runtime/ngx_frame.h"

// Evaluate a constant neutral scene and check actual half-float readback
// after reusing each command allocator. The colour must change on reset.
static int check_frames(ID3D11Device *dev,ID3D11DeviceContext *ctx,NgxEval eval,int mode) {
    NgxFrame f={.fx=.529f,.fy=-.94f,.far_z=1.000033f,.ms=16.667f};
    ID3D11RenderTargetView *rt[NGX_OUTPUT]={0};
    ID3D11Texture2D *read=NULL;
    for(int i=0;i<NGX_COUNT;i++) {
        int out=i==NGX_OUTPUT;
        if(!out && mode==1 && i>=NGX_NORMAL) continue;
        D3D11_TEXTURE2D_DESC desc={.Width=out?1920:1280,.Height=out?1296:864,.MipLevels=1,.ArraySize=1,
            .SampleDesc={1,0},.BindFlags=D3D11_BIND_SHADER_RESOURCE|(out?D3D11_BIND_UNORDERED_ACCESS:D3D11_BIND_RENDER_TARGET),
            .Format=i==NGX_MOTION?DXGI_FORMAT_R16G16_FLOAT:i==NGX_DISTANCE||i==NGX_DEPTH?
                DXGI_FORMAT_R32_FLOAT:DXGI_FORMAT_R16G16B16A16_FLOAT};
        ID3D11Texture2D *t=NULL;
        if(FAILED(ID3D11Device_CreateTexture2D(dev,&desc,NULL,&t))) return 0;
        f.res[i]=(ID3D11Resource*)t;
        if(out) {
            desc.Usage=D3D11_USAGE_STAGING; desc.BindFlags=0; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            if(FAILED(ID3D11Device_CreateTexture2D(dev,&desc,NULL,&read))) return 0;
        } else {
            if(FAILED(ID3D11Device_CreateRenderTargetView(dev,f.res[i],NULL,&rt[i]))) return 0;
            float value=i==NGX_DEPTH?.8f:i==NGX_DIFFUSE?.5f:i==NGX_SPECULAR?.04f:0;
            float values[4]={value,value,i==NGX_NORMAL?-1:value,.6f};
            ID3D11DeviceContext_ClearRenderTargetView(ctx,rt[i],values);
        }
    }
    unsigned sample[2]={0};
    for(int i=0;i<8;i++) {
        float c=i<4?.1f:.6f, color[4]={c,c,c,1};
        ID3D11DeviceContext_ClearRenderTargetView(ctx,rt[NGX_COLOR],color);
        f.reset=i%4==0;
        if(!eval(&f)) return 0;
        if(i%4==3) {
            ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource*)read,f.res[NGX_OUTPUT]);
            D3D11_MAPPED_SUBRESOURCE map;
            if(FAILED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource*)read,0,D3D11_MAP_READ,0,&map))) return 0;
            sample[i/4]=((unsigned short*)((char*)map.pData+648*map.RowPitch))[960*4];
            ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource*)read,0);
        }
    }
    for(int i=0;i<NGX_OUTPUT;i++) if(rt[i]) ID3D11RenderTargetView_Release(rt[i]);
    for(int i=0;i<NGX_COUNT;i++) if(f.res[i]) ID3D11Resource_Release(f.res[i]);
    ID3D11Texture2D_Release(read);
    printf("NGX mode %d output fp16 %x -> %x\n",mode,sample[0],sample[1]);
    return sample[0]>0 && sample[1]>sample[0] && sample[1]<0x7c00;
}

int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IONBF,0);
    ID3D11Device *dev=NULL;
    ID3D11DeviceContext *ctx=NULL;
    HRESULT hr=argc>1 ? host12_start(0,&dev,&ctx) :
        D3D11CreateDevice(NULL,D3D_DRIVER_TYPE_HARDWARE,NULL,0,NULL,0,D3D11_SDK_VERSION,&dev,NULL,&ctx);
    if(FAILED(hr)) return 1;
    HMODULE module=LoadLibraryW(L"stw_ngx.dll");
    if(!module) { fprintf(stderr,"LoadLibrary: %lu\n",GetLastError()); return 2; }
    NgxBegin begin=(NgxBegin)(void*)GetProcAddress(module,"ngx_begin");
    NgxEval eval=(NgxEval)(void*)GetProcAddress(module,"ngx_eval");
    void (*stop)(void)=(void*)GetProcAddress(module,"ngx_stop");
    wchar_t path[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH,path);
    if(!begin || !stop || !eval) return 3;
    int success=1;
    for(int mode=1;mode<=2;mode++) {
        int result=begin(dev,ctx,path,1280,864,1920,1296,mode,host12_queue());
        printf("requested %d created %d\n",mode,result);
        int expected=argc>1 ? mode : 1;
        if(result!=expected || !check_frames(dev,ctx,eval,expected)) success=0;
    }
    stop();
    return success?0:4;
}
