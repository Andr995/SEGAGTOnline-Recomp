// Optional MSVC module. NGX uses the Microsoft C++ ABI, the host uses C.
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <cstdio>
#include <type_traits>
#include <nvsdk_ngx_helpers_d3d.h>
#include <nvsdk_ngx_helpers_dlssd_d3d.h>

#define API extern "C" __declspec(dllexport)
static NVSDK_NGX_Parameter *params;
static NVSDK_NGX_Handle *handle;
static ID3D11Device *device;
static ID3D11DeviceContext *ctx;
static unsigned iw, ih, ow, oh;
static int mode;
static ID3D11On12Device2 *interop;
static ID3D12Device *dev12;
static ID3D12CommandQueue *queue;
static ID3D12GraphicsCommandList *list;
static ID3D12CommandAllocator *alloc[3];
static ID3D12Fence *fence;
static UINT64 serial;
template<class T> static void drop(T*&p) { if(p) p->Release(); p=nullptr; }

static bool wait_for(UINT64 target) {
    return !target || fence->GetCompletedValue()>=target ||
           SUCCEEDED(fence->SetEventOnCompletion(target,nullptr));
}
static bool record() {
    auto a=alloc[serial%3];
    return (serial<3 || wait_for(serial-2)) && SUCCEEDED(a->Reset()) && SUCCEEDED(list->Reset(a,nullptr));
}
static bool submit() {
    if(FAILED(list->Close())) return false;
    ID3D12CommandList *commands[]={list};
    queue->ExecuteCommandLists(1,commands);
    if(FAILED(queue->Signal(fence,serial+1))) return false;
    ++serial;
    return true;
}
static bool native12(ID3D11Device *d, IUnknown *q) {
    if(FAILED(d->QueryInterface(IID_PPV_ARGS(&interop))) ||
       FAILED(q->QueryInterface(IID_PPV_ARGS(&queue))) ||
       FAILED(queue->GetDevice(IID_PPV_ARGS(&dev12))) ||
       FAILED(dev12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
    for(auto &a:alloc)
        if(FAILED(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&a)))) return false;
    return SUCCEEDED(dev12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,alloc[0],nullptr,IID_PPV_ARGS(&list)))
        && SUCCEEDED(list->Close());
}

static void release_feature() {
    if(dev12 && serial) wait_for(serial);
    if(handle) {
        if(dev12) NVSDK_NGX_D3D12_ReleaseFeature(handle);
        else NVSDK_NGX_D3D11_ReleaseFeature(handle);
    }
    handle=nullptr;
    mode=0;
}

API void ngx_stop() {
    release_feature();
    if(dev12) {
        if(params) NVSDK_NGX_D3D12_DestroyParameters(params);
        if(device) NVSDK_NGX_D3D12_Shutdown1(dev12);
        device=nullptr;
    } else if(params) NVSDK_NGX_D3D11_DestroyParameters(params);
    drop(list); for(auto &a:alloc) drop(a);
    drop(fence); drop(dev12); drop(queue); drop(interop); serial=0;
    params=nullptr;
    if(device) NVSDK_NGX_D3D11_Shutdown1(device);
    device=nullptr;
}

API int ngx_begin(ID3D11Device *dev, ID3D11DeviceContext *context, const wchar_t *dir,
                  unsigned width,unsigned height,unsigned outW,unsigned outH,int requested,IUnknown *q) {
    if(!device) {
        if(q && !native12(dev,q)) { ngx_stop(); return 0; }
        const char *id="8a1a6876-a90f-4abf-a7cc-d90bb0b5e6e2";
        auto r=dev12 ? NVSDK_NGX_D3D12_Init_with_ProjectID(id,NVSDK_NGX_ENGINE_TYPE_CUSTOM,"1.0",dir,dev12)
                     : NVSDK_NGX_D3D11_Init_with_ProjectID(id,
                  NVSDK_NGX_ENGINE_TYPE_CUSTOM,"1.0",dir,dev);
        if(NVSDK_NGX_FAILED(r)) { fprintf(stderr,"[ngx] init %#x\n",r); ngx_stop(); return 0; }
        device=dev; ctx=context;
        r=dev12 ? NVSDK_NGX_D3D12_GetCapabilityParameters(&params) : NVSDK_NGX_D3D11_GetCapabilityParameters(&params);
        if(NVSDK_NGX_FAILED(r)) { fprintf(stderr,"[ngx] capabilities %#x\n",r); ngx_stop(); return 0; }
    }
    // The D3D11 RR backend advertises support but faults at evaluation on
    // the tested driver. Only submit RR through the native D3D12 backend.
    if(requested==2 && !dev12) {
        fprintf(stderr,"[ngx] RR requires native DX12, selecting SR\n");
        requested=1;
    }
    if(mode==requested && iw==width && ih==height && ow==outW && oh==outH) return mode;
    release_feature();
    iw=width; ih=height; ow=outW; oh=outH;
    int sr=0,rr=0;
    params->Get(NVSDK_NGX_Parameter_SuperSampling_Available,&sr);
    params->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available,&rr);
    fprintf(stderr,"[ngx] available SR=%d RR=%d, %ux%u -> %ux%u\n",sr,rr,iw,ih,ow,oh);
    const int flags=NVSDK_NGX_DLSS_Feature_Flags_MVLowRes|NVSDK_NGX_DLSS_Feature_Flags_IsHDR|NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    auto quality=iw*2==ow ? NVSDK_NGX_PerfQuality_Value_MaxPerf : NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if(requested==2 && rr) {
        NVSDK_NGX_DLSSD_Create_Params p={NVSDK_NGX_DLSS_Denoise_Mode_DLUnified,
            NVSDK_NGX_DLSS_Roughness_Mode_Packed,NVSDK_NGX_DLSS_Depth_Type_HW,
            iw,ih,ow,oh,quality,flags,false};
        if(dev12 && !record()) return 0;
        auto r=dev12 ? NGX_D3D12_CREATE_DLSSD_EXT(list,1,1,&handle,params,&p)
                     : NGX_D3D11_CREATE_DLSSD_EXT(ctx,&handle,params,&p);
        if(dev12 && !submit()) return 0;
        fprintf(stderr,"[ngx] create RR %#x\n",r);
        if(NVSDK_NGX_SUCCEED(r)) return mode=2;
    }
    if(sr) {
        NVSDK_NGX_DLSS_Create_Params p={{iw,ih,ow,oh,quality},flags,false};
        if(dev12 && !record()) return 0;
        auto r=dev12 ? NGX_D3D12_CREATE_DLSS_EXT(list,1,1,&handle,params,&p)
                     : NGX_D3D11_CREATE_DLSS_EXT(ctx,&handle,params,&p);
        if(dev12 && !submit()) return 0;
        fprintf(stderr,"[ngx] create SR %#x\n",r);
        if(NVSDK_NGX_SUCCEED(r)) return mode=1;
    }
    return 0;
}

#include "ngx_frame.h"

template<class Eval,class Res> static void common(Eval &e,Res **r,const NgxFrame &frame) {
    e.pInDepth=r[NGX_DEPTH];
    e.pInMotionVectors=r[NGX_MOTION];
    e.InRenderSubrectDimensions={iw,ih};
    e.InJitterOffsetX=frame.jx;
    e.InJitterOffsetY=frame.jy;
    e.InReset=frame.reset;
    e.InMVScaleX=e.InMVScaleY=1.f;
    e.InPreExposure=e.InExposureScale=1.f;
    e.InFrameTimeDeltaInMsec=frame.ms;
}
template<class Res> static NVSDK_NGX_Result evaluate(Res **r,const NgxFrame &frame) {
    constexpr bool native=std::is_same_v<Res,ID3D12Resource>;
    if(mode==2) {
        std::conditional_t<native,NVSDK_NGX_D3D12_DLSSD_Eval_Params,NVSDK_NGX_D3D11_DLSSD_Eval_Params> e={};
        common(e,r,frame);
        e.pInColor=r[NGX_COLOR]; e.pInOutput=r[NGX_OUTPUT];
        e.pInNormals=r[NGX_NORMAL]; e.pInDiffuseAlbedo=r[NGX_DIFFUSE];
        e.pInSpecularAlbedo=r[NGX_SPECULAR]; e.pInSpecularHitDistance=r[NGX_DISTANCE];
        // Our submitted triangles and normals are already in view space.
        float view[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
        float clip[16]={2*frame.fx,0,0,0, 0,-2*frame.fy,0,0, 0,0,frame.far_z,1, 0,0,-1,0};
        e.pInWorldToViewMatrix=view; e.pInViewToClipMatrix=clip;
        if constexpr(native) return NGX_D3D12_EVALUATE_DLSSD_EXT(list,handle,params,&e);
        else return NGX_D3D11_EVALUATE_DLSSD_EXT(ctx,handle,params,&e);
    }
    std::conditional_t<native,NVSDK_NGX_D3D12_DLSS_Eval_Params,NVSDK_NGX_D3D11_DLSS_Eval_Params> e={};
    common(e,r,frame);
    e.Feature.pInColor=r[NGX_COLOR]; e.Feature.pInOutput=r[NGX_OUTPUT];
    if constexpr(native) return NGX_D3D12_EVALUATE_DLSS_EXT(list,handle,params,&e);
    else return NGX_D3D11_EVALUATE_DLSS_EXT(ctx,handle,params,&e);
}

API int ngx_eval(const NgxFrame *frame) {
    if(!handle || !mode) return 0;
    NVSDK_NGX_Result result=NVSDK_NGX_Result_FAIL_InvalidParameter;
    if(dev12) {
        if(!record()) return 0;
        ID3D12Resource *resources[NGX_COUNT]={};
        D3D12_RESOURCE_BARRIER barriers[NGX_COUNT]={};
        unsigned n=0;
        bool ok=true;
        for(int i=0;i<NGX_COUNT;i++) {
            auto r=frame->res[i];
            if(!r) continue;
            if(FAILED(interop->UnwrapUnderlyingResource(r,queue,IID_PPV_ARGS(&resources[i])))) {
                ok=false; break;
            }
            auto &b=barriers[n++];
            b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition={resources[i],D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,
                i==NGX_OUTPUT ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        }
        ctx->Flush();
        if(ok) {
            list->ResourceBarrier(n,barriers);
            result=evaluate(resources,*frame);
            for(unsigned i=0;i<n;i++) {
                auto &t=barriers[i].Transition;
                t.StateBefore=t.StateAfter;
                t.StateAfter=D3D12_RESOURCE_STATE_COMMON;
            }
            list->ResourceBarrier(n,barriers);
        }
        bool sent=submit();
        for(int i=0;i<NGX_COUNT;i++) if(resources[i]) {
            if(FAILED(interop->ReturnUnderlyingResource(frame->res[i],sent?1:0,&serial,&fence))) ok=false;
            drop(resources[i]);
        }
        if(!ok || !sent) { fprintf(stderr,"[ngx] DX12 resource exchange failed\n"); return 0; }
    } else {
        ID3D11Resource *inputs[NGX_COUNT];
        memcpy(inputs,frame->res,sizeof inputs);
        result=evaluate(inputs,*frame);
    }
    if(NVSDK_NGX_FAILED(result)) { fprintf(stderr,"[ngx] evaluate failed %#x\n",result); return 0; }
    return 1;
}
