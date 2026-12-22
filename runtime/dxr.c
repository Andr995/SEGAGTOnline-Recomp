/* D3D12 inline ray queries for the D3D11 presenter. All calls are made
 * under gpu_lock. Each slot owns its upload, command allocator, output
 * and shared GPU fence. The queue reuses scratch and AS storage in order. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11_4.h>
#include "../tools/dxr/include/d3d12.h"
#include <math.h>
#include <stdio.h>
#include "dxr.h"
#include "dxr_shader.h"

typedef struct { float pos[3], uv[2]; uint32_t tint, material; float normal[3]; } Vertex;
enum { W=512, H=288, SLOTS=3, MAXV=196608, MAXI=393216, MAXT=4096,
       VOFF=256, IOFF=VOFF+MAXV*sizeof(Vertex), TOFF=IOFF+MAXI*4,
       TILE_BYTES=DXR_TILE*DXR_TILE*4, SCENE_BYTES=TOFF+MAXT*TILE_BYTES, MAP_BYTES=W*H*16 };
typedef struct {
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList4 *cmd;
    ID3D12Resource *upload, *image;
    ID3D12Fence *fence;
    ID3D11Fence *readFence;
    ID3D11ShaderResourceView *view;
    UINT64 serial;
    BYTE *data;
} Slot;
static Slot slots[SLOTS], *current;
static ID3D12Device5 *device;
static ID3D11DeviceContext4 *context;
static ID3D12CommandQueue *queue;
static ID3D12RootSignature *root;
static ID3D12PipelineState *pipeline;
static ID3D12Resource *blas, *tlas, *scratch, *result, *scene;
static D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom, top;
static D3D12_RAYTRACING_GEOMETRY_DESC geom;
static unsigned frameId, nv, ni, nt, submitted, paintTris;
static int ready, verbose;
static int paths, temporal;
void dxr_path_mode(int enabled,int accumulate) { paths=enabled; temporal=accumulate; }
#define ADDRESS(r) ID3D12Resource_GetGPUVirtualAddress(r)
#define CHECK(expr) do { HRESULT hr_=(expr); if (FAILED(hr_)) { \
    fprintf(stderr,"[dxr] disabled at line %d, HRESULT %#lx\n",__LINE__,(unsigned long)hr_); \
    ready=-1; return 0; } } while (0)

static HRESULT buffer(ID3D12Resource **dst, UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap={.Type=type,.CreationNodeMask=1,.VisibleNodeMask=1};
    D3D12_RESOURCE_DESC d={.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER,.Width=size,.Height=1,
        .DepthOrArraySize=1,.MipLevels=1,.SampleDesc={1,0},.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    if (type==D3D12_HEAP_TYPE_DEFAULT) d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return ID3D12Device5_CreateCommittedResource(device,&heap,D3D12_HEAP_FLAG_NONE,&d,state,NULL,
        &IID_ID3D12Resource,(void**)dst);
}

static HRESULT share(ID3D11Device5 *host, ID3D12DeviceChild *obj, int fence, void **out) {
    HANDLE handle=NULL;
    HRESULT hr=ID3D12Device5_CreateSharedHandle(device,obj,NULL,GENERIC_ALL,NULL,&handle);
    if (FAILED(hr)) return hr;
    hr=fence ? ID3D11Device5_OpenSharedFence(host,handle,&IID_ID3D11Fence,out)
             : ID3D11Device5_OpenSharedResource1(host,handle,&IID_ID3D11Texture2D,out);
    CloseHandle(handle);
    return hr;
}

int dxr_start(ID3D11Device *dev, ID3D11DeviceContext *ctx) {
    if (ready) return ready>0;
    ready=-1;
    verbose=getenv("STW_DXR_TRACE")!=NULL;
    HMODULE lib=LoadLibraryExW(L"d3d12.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D12_CREATE_DEVICE create=lib ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(lib,"D3D12CreateDevice") : NULL;
    if (!create) { fprintf(stderr,"[dxr] Direct3D 12 unavailable\n"); return 0; }
    IDXGIDevice *dxgi=NULL;
    IDXGIAdapter *adapter=NULL;
    CHECK(ID3D11Device_QueryInterface(dev,&IID_IDXGIDevice,(void**)&dxgi));
    CHECK(IDXGIDevice_GetAdapter(dxgi,&adapter));
    IDXGIDevice_Release(dxgi);
    HRESULT hr=create((IUnknown*)adapter,D3D_FEATURE_LEVEL_12_0,&IID_ID3D12Device5,(void**)&device);
    IDXGIAdapter_Release(adapter);
    CHECK(hr);
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 caps={0};
    CHECK(ID3D12Device5_CheckFeatureSupport(device,D3D12_FEATURE_D3D12_OPTIONS5,&caps,sizeof caps));
    if (caps.RaytracingTier<D3D12_RAYTRACING_TIER_1_1) {
        fprintf(stderr,"[dxr] adapter lacks tier 1.1\n"); return 0;
    }
    ID3D11Device5 *host=NULL;
    CHECK(ID3D11Device_QueryInterface(dev,&IID_ID3D11Device5,(void**)&host));
    CHECK(ID3D11DeviceContext_QueryInterface(ctx,&IID_ID3D11DeviceContext4,(void**)&context));
    D3D12_COMMAND_QUEUE_DESC q={.Type=D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device5_CreateCommandQueue(device,&q,&IID_ID3D12CommandQueue,(void**)&queue));
    CHECK(ID3D12Device5_CreateRootSignature(device,0,dxr_shader,sizeof dxr_shader,&IID_ID3D12RootSignature,(void**)&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso={.pRootSignature=root,.CS={dxr_shader,sizeof dxr_shader}};
    CHECK(ID3D12Device5_CreateComputePipelineState(device,&pso,&IID_ID3D12PipelineState,(void**)&pipeline));

    geom.Type=D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geom.Flags=D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geom.Triangles.VertexFormat=DXGI_FORMAT_R32G32B32_FLOAT;
    geom.Triangles.VertexBuffer.StrideInBytes=sizeof(Vertex);
    geom.Triangles.IndexFormat=DXGI_FORMAT_R32_UINT;
    geom.Triangles.VertexCount=MAXV;
    geom.Triangles.IndexCount=MAXI;
    bottom.Inputs.Type=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    bottom.Inputs.Flags=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    bottom.Inputs.NumDescs=1;
    bottom.Inputs.pGeometryDescs=&geom;
    top.Inputs.Type=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Inputs.NumDescs=1;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO a={0}, b={0};
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(device,&bottom.Inputs,&a);
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(device,&top.Inputs,&b);
    UINT64 bytes=a.ScratchDataSizeInBytes>b.ScratchDataSizeInBytes?a.ScratchDataSizeInBytes:b.ScratchDataSizeInBytes;
    CHECK(buffer(&blas,a.ResultDataMaxSizeInBytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
    CHECK(buffer(&tlas,b.ResultDataMaxSizeInBytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
    CHECK(buffer(&scratch,bytes,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    CHECK(buffer(&result,MAP_BYTES,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    CHECK(buffer(&scene,SCENE_BYTES,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST));
    bottom.DestAccelerationStructureData=ADDRESS(blas);
    top.DestAccelerationStructureData=ADDRESS(tlas);
    top.ScratchAccelerationStructureData=bottom.ScratchAccelerationStructureData=ADDRESS(scratch);
    for (int i=0;i<SLOTS;i++) {
        Slot *s=&slots[i];
        CHECK(ID3D12Device5_CreateCommandAllocator(device,q.Type,&IID_ID3D12CommandAllocator,(void**)&s->alloc));
        CHECK(ID3D12Device5_CreateCommandList(device,0,q.Type,s->alloc,pipeline,&IID_ID3D12GraphicsCommandList4,(void**)&s->cmd));
        CHECK(ID3D12GraphicsCommandList4_Close(s->cmd));
        CHECK(buffer(&s->upload,SCENE_BYTES,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ));
        D3D12_RANGE empty={0};
        CHECK(ID3D12Resource_Map(s->upload,0,&empty,(void**)&s->data));
        D3D12_RAYTRACING_INSTANCE_DESC inst={0};
        inst.InstanceMask=255;
        inst.Transform[0][0]=inst.Transform[1][1]=inst.Transform[2][2]=1;
        inst.AccelerationStructure=ADDRESS(blas);
        memcpy(s->data,&inst,sizeof inst);
        CHECK(ID3D12Device5_CreateFence(device,0,D3D12_FENCE_FLAG_SHARED,&IID_ID3D12Fence,(void**)&s->fence));
        CHECK(share(host,(ID3D12DeviceChild*)s->fence,1,(void**)&s->readFence));
        D3D12_HEAP_PROPERTIES heap={.Type=D3D12_HEAP_TYPE_DEFAULT,.CreationNodeMask=1,.VisibleNodeMask=1};
        D3D12_RESOURCE_DESC img={.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D,.Width=W,.Height=H*2,
            .DepthOrArraySize=1,.MipLevels=1,.Format=DXGI_FORMAT_R16G16B16A16_UINT,.SampleDesc={1,0},
            .Flags=D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        CHECK(ID3D12Device5_CreateCommittedResource(device,&heap,D3D12_HEAP_FLAG_SHARED,&img,
              D3D12_RESOURCE_STATE_COMMON,NULL,&IID_ID3D12Resource,(void**)&s->image));
        ID3D11Texture2D *tex=NULL;
        CHECK(share(host,(ID3D12DeviceChild*)s->image,0,(void**)&tex));
        CHECK(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource*)tex,NULL,&s->view));
        ID3D11Texture2D_Release(tex);
    }
    ID3D11Device5_Release(host);
    ready=1;
    fprintf(stderr,"[dxr] tier 1.1, diffuse GI + reflections + shadows %ux%u, shared D3D11/12 surfaces\n",W,H);
    return 1;
}

/* Convert the composite screen-space transform to the same eye space
 * used by the depth reconstruction in race_fx.h. For each draw,
 * zclip / w = A - B / w. Dividing by B removes model-dependent scale. */
void dxr_collect(const GpuDraw *d, uint32_t frame, float fx, float fy, const uint32_t *tile) {
    if (ready!=1 || d->point_list || !(d->attr_mask&1) || !d->depth_enable ||
        !d->depth_write || d->psh.alpha_test || !d->nverts || d->nverts%3 ||
        !fx || !fy || !(d->color_mask&0x10101)) return;
    if (frameId!=frame) {
        frameId=frame; nv=ni=nt=paintTris=0;
        current=&slots[submitted%SLOTS];
        if (ID3D12Fence_GetCompletedValue(current->fence)<current->serial) current=NULL;
    }
    if (!current || d->nuniq>MAXV-nv || d->nverts>MAXI-ni) return;
    const float *m=d->consts;
    int paint=reflective_panel(d);
    // Opaque ray queries must not turn window decals or blended light
    // overlays into solid geometry in front of the body.
    if (d->blend_enable && !paint) return;
    double ww=0,zw=0;
    for (int j=0;j<3;j++) {
        ww+=(double)m[12+j]*m[12+j];
        zw+=(double)m[8+j]*m[12+j];
    }
    if (ww<1e-8 || d->clip_max<=0) return;
    double a=zw/ww;
    double b=(a*m[15]-m[11])/d->clip_max;
    if (!(b>1e-6 && b<1e10)) return;
    float mat[3][4];
    for (int j=0;j<4;j++) {
        mat[0][j]=(m[j]+(m[44]-320.)*m[12+j])/(640.*fx*b);
        mat[1][j]=(m[4+j]+(m[45]-288.)*m[12+j])/(576.*fy*b);
        mat[2][j]=m[12+j]/b;
    }
    Vertex *out=(Vertex*)(current->data+VOFF)+nv;
    int textured=tile && nt<MAXT && (d->attr_mask&512) && !d->tex[0].cube &&
                 d->tex[0].normalized && !m[128];
    unsigned uvSlot=4*__builtin_popcount(d->attr_mask&511);
    unsigned normalSlot=4*__builtin_popcount(d->attr_mask&3);
    unsigned colSlot=4*__builtin_popcount(d->attr_mask&7);
    uint32_t material=(textured ? nt+1 : 0) | (paint ? 0x10000u : 0);
    float nearZ=2000, farZ=-100;
    for (uint32_t i=0;i<d->nuniq;i++) {
        const float *v=d->verts+i*4*d->vstride;
        for (int j=0;j<3;j++) {
            float x=mat[j][0]*v[0]+mat[j][1]*v[1]+mat[j][2]*v[2]+mat[j][3]*v[3];
            if (!(fabsf(x)<1e7f)) return;
            out[i].pos[j]=x;
            // Same rotation as the reconstructed camera-space position.
            const float *n=v+normalSlot;
            out[i].normal[j]=paint ? mat[j][0]*n[0]+mat[j][1]*n[1]+mat[j][2]*n[2] : 0;
            if (j==2) { if (x<nearZ) nearZ=x; if (x>farZ) farZ=x; }
        }
        float u=textured ? v[uvSlot] : 0, t=textured ? v[uvSlot+1] : 0;
        if (textured && m[60]) {
            float s=u;
            u=m[64]*s+m[65]*t+m[67]; t=m[68]*s+m[69]*t+m[71];
        }
        out[i].uv[0]=fabsf(u)<1e6f ? u : 0;
        out[i].uv[1]=fabsf(t)<1e6f ? t : 0;
        uint32_t tint=textured ? 0xffffff : 0x999999;
        if (!m[56] && (d->attr_mask&8)) {
            tint=0;
            for (int j=0;j<3;j++) {
                float c=v[colSlot+j];
                tint|=(uint32_t)(c>0 ? (c<1 ? c*255 : 255) : 0)<<(16-j*8);
            }
        }
        out[i].tint=tint;
        out[i].material=material;
    }
    if (nearZ>1850 || farZ< -40) return;
    uint32_t *idx=(uint32_t*)(current->data+IOFF)+ni;
    for (uint32_t i=0;i<d->nverts;i++) {
        if (d->indices[i]>=d->nuniq) return;
        idx[i]=nv+d->indices[i];
    }
    if (textured) { memcpy(current->data+TOFF+nt*TILE_BYTES,tile,TILE_BYTES); nt++; }
    if (paint) paintTris+=d->nverts/3;
    nv+=d->nuniq; ni+=d->nverts;
}

static void transition(ID3D12GraphicsCommandList4 *cmd, ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b={.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition.pResource=r;
    b.Transition.StateBefore=before;
    b.Transition.StateAfter=after;
    ID3D12GraphicsCommandList4_ResourceBarrier(cmd,1,&b);
}

ID3D11ShaderResourceView *dxr_trace(uint32_t frame, float fx, float fy, unsigned quality) {
    Slot *s=current;
    if (ready!=1 || frameId!=frame || !s || !ni) return NULL;
    ID3D12GraphicsCommandList4 *cmd=s->cmd;
    CHECK(ID3D12CommandAllocator_Reset(s->alloc));
    CHECK(ID3D12GraphicsCommandList4_Reset(cmd,s->alloc,pipeline));
    geom.Triangles.IndexCount=ni;
    geom.Triangles.VertexCount=nv;
    // Keep repeated secondary hit lookups local to VRAM.
    ID3D12GraphicsCommandList4_CopyBufferRegion(cmd,scene,VOFF,s->upload,VOFF,nv*sizeof(Vertex));
    ID3D12GraphicsCommandList4_CopyBufferRegion(cmd,scene,IOFF,s->upload,IOFF,ni*4);
    if (nt) ID3D12GraphicsCommandList4_CopyBufferRegion(cmd,scene,TOFF,s->upload,TOFF,nt*TILE_BYTES);
    transition(cmd,scene,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    geom.Triangles.VertexBuffer.StartAddress=ADDRESS(scene)+VOFF;
    geom.Triangles.IndexBuffer=ADDRESS(scene)+IOFF;
    top.Inputs.InstanceDescs=ADDRESS(s->upload);
    D3D12_RESOURCE_BARRIER uav={.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV};
    ID3D12GraphicsCommandList4_ResourceBarrier(cmd,1,&uav);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cmd,&bottom,0,NULL);
    ID3D12GraphicsCommandList4_ResourceBarrier(cmd,1,&uav);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cmd,&top,0,NULL);
    ID3D12GraphicsCommandList4_ResourceBarrier(cmd,1,&uav);
    struct { float fx,fy; UINT w,h,samples,bounces; float phase; } camera={
        fx,fy,W,H,paths ? quality+1 : quality==2 ? 6 : quality==1 ? 4 : 2,
        paths ? (quality==2 ? 3 : 2) : 1, paths && temporal ? (frame%64)*.618034f : 0.f};
    ID3D12GraphicsCommandList4_SetComputeRootSignature(cmd,root);
    ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cmd,0,7,&camera,0);
    ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cmd,1,ADDRESS(tlas));
    ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cmd,2,geom.Triangles.VertexBuffer.StartAddress);
    ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cmd,3,geom.Triangles.IndexBuffer);
    ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cmd,4,ADDRESS(result));
    ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cmd,5,ADDRESS(scene)+TOFF);
    ID3D12GraphicsCommandList4_Dispatch(cmd,W/8,H/8,1);
    transition(cmd,scene,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
    transition(cmd,result,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(cmd,s->image,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst={.pResource=s->image,.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src={.pResource=result,.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Footprint=(D3D12_SUBRESOURCE_FOOTPRINT){DXGI_FORMAT_R16G16B16A16_UINT,W,H*2,1,W*8};
    ID3D12GraphicsCommandList4_CopyTextureRegion(cmd,&dst,0,0,0,&src,NULL);
    transition(cmd,s->image,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    transition(cmd,result,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(ID3D12GraphicsCommandList4_Close(cmd));
    ID3D12CommandList *list=(ID3D12CommandList*)cmd;
    ID3D12CommandQueue_ExecuteCommandLists(queue,1,&list);
    CHECK(ID3D12CommandQueue_Signal(queue,s->fence,++s->serial));
    CHECK(ID3D11DeviceContext4_Wait(context,s->readFence,s->serial));
    if (verbose && submitted%120==0)
        fprintf(stderr,"[dxr] frame=%u vertices=%u triangles=%u dispatch=%u tiles=%u paint=%u gi_samples=%u bounces=%u\n",
                frame,nv,ni/3,submitted,nt,paintTris,camera.samples,camera.bounces);
    submitted++;
    return s->view;
}
void dxr_consumed(void) {
    if (current && FAILED(ID3D11DeviceContext4_Signal(context,current->readFence,++current->serial))) {
        fprintf(stderr,"[dxr] shared fence signal failed\n"); ready=-1;
    }
    current=NULL;
}
