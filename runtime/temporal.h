/* Private to gpu_d3d11.c. Only the PAL race surface is rendered at the
 * input resolution. HUD, menus and other render targets stay native. */
#include "ngx_frame.h"
static NgxBegin ngx_begin;
static NgxEval ngx_eval;
static void (*ngx_stop)(void);
static int paths_enabled, dlss_failed;
static NgxFrame inputs;
static ID3D11RenderTargetView *guide[NGX_OUTPUT];
static ID3D11ShaderResourceView *reconstructed;
static uint32_t motion_frame, evaluated_frame, last_camera;
static unsigned matched,draws;
static int trace_dlss;
static void drop_guides(void) {
    for(int i=0;i<NGX_OUTPUT;i++) if(guide[i]) {
        ID3D11RenderTargetView_Release(guide[i]); guide[i]=NULL;
    }
    if(reconstructed) ID3D11ShaderResourceView_Release(reconstructed);
    reconstructed=NULL;
    for(int i=0;i<NGX_COUNT;i++) if(inputs.res[i]) ID3D11Resource_Release(inputs.res[i]);
    memset(&inputs,0,sizeof inputs);
    motion_frame=evaluated_frame=0;
    dlss_mode=0;
}
static void shutdown_ng(void) {
    drop_guides();
    if(ngx_stop) ngx_stop();
}
static int load_ng(void) {
    if(ngx_begin) return 1;
    wchar_t file[MAX_PATH];
    DWORD n=GetModuleFileNameW(NULL,file,MAX_PATH);
    if(!n || n>=MAX_PATH) return 0;
    wchar_t *base=wcsrchr(file,L'\\');
    if(!base || base-file>MAX_PATH-16) return 0;
    wcscpy(base+1,L"stw_ngx.dll");
    HMODULE mod=LoadLibraryExW(file,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!mod) { fprintf(stderr,"[ngx] module unavailable %lu\n",GetLastError()); return 0; }
    ngx_begin=(NgxBegin)(void*)GetProcAddress(mod,"ngx_begin");
    ngx_eval=(NgxEval)(void*)GetProcAddress(mod,"ngx_eval");
    ngx_stop=(void(*)(void))(void*)GetProcAddress(mod,"ngx_stop");
    if(!ngx_begin || !ngx_eval || !ngx_stop) { ngx_begin=NULL; return 0; }
    atexit(shutdown_ng);
    return 1;
}
static void configure_ng(void) {
    drop_guides();
    if(!requested_dlss || gscale<=4 || dlss_failed || !race_ps[0] || !race_cb || !load_ng()) return;
    unsigned w=scaled_x(640,640,576),h=SCL(576);
    unsigned iw=dlss_extent(w),ih=dlss_extent(h);
    wchar_t dir[MAX_PATH];
    if(!MultiByteToWideChar(CP_UTF8,0,stw_data_dir(),-1,dir,MAX_PATH)) return;
    int want=requested_dlss>=2 && use_dxr ? 2 : 1;
    int mode=ngx_begin(dev,ctx,dir,iw,ih,w,h,want,host12_queue());
    if(!mode) { fprintf(stderr,"[ngx] unavailable, using native resolution\n"); return; }
    for(int i=0;i<NGX_COUNT;i++) {
        if(mode==1 && i>=NGX_NORMAL && i<NGX_OUTPUT) continue;
        int output=i==NGX_OUTPUT;
        DXGI_FORMAT fmt=i==NGX_MOTION ? DXGI_FORMAT_R16G16_FLOAT :
            i==NGX_DEPTH || i==NGX_DISTANCE ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
        D3D11_TEXTURE2D_DESC desc={.Width=output?w:iw,.Height=output?h:ih,.MipLevels=1,.ArraySize=1,
            .Format=fmt,.SampleDesc={1,0},.BindFlags=D3D11_BIND_SHADER_RESOURCE|
            (output?D3D11_BIND_UNORDERED_ACCESS:D3D11_BIND_RENDER_TARGET)};
        ID3D11Texture2D *tex=NULL;
        if(FAILED(ID3D11Device_CreateTexture2D(dev,&desc,NULL,&tex))) goto fail;
        inputs.res[i]=(ID3D11Resource*)tex;
        if(output) {
            if(FAILED(ID3D11Device_CreateShaderResourceView(dev,inputs.res[i],NULL,&reconstructed))) goto fail;
        } else if(FAILED(ID3D11Device_CreateRenderTargetView(dev,inputs.res[i],NULL,&guide[i]))) goto fail;
    }
    dlss_mode=mode;
    trace_dlss=getenv("STW_NGX_TRACE")!=NULL;
    fprintf(stderr,"[ngx] race %s, input %ux%u target %ux%u\n",mode==2?"RR":"SR",iw,ih,w,h);
    return;
fail:
    fprintf(stderr,"[ngx] guide creation failed\n");
    drop_guides();
}
static float halton(unsigned i,unsigned base) {
    float x=0, f=1;
    for(;i;i/=base) { f/=base; x+=f*(i%base); }
    return x-.5f;
}
static void start_motion(unsigned frame) {
    if(motion_frame==frame) return;
    motion_frame=frame;
    float zero[4]={0};
    ID3D11DeviceContext_ClearRenderTargetView(ctx,guide[NGX_MOTION],zero);
    unsigned period=requested_dlss==3 ? 32 : 18;
    inputs.jx=halton(frame%period+1,2);
    inputs.jy=halton(frame%period+1,3);
    matched=draws=0;
}
/* Match rigid draws in adjacent frames by object-space geometry. Distinct
 * instances of the same mesh get the closest unused prior translation. */
typedef struct { uint64_t key; uint32_t frame,used; float rows[12]; } Pose;
static Pose history[2][4096];
static void track_draw(const GpuDraw *d,float *out,float *t,unsigned w,unsigned h) {
    const float *m=d->consts;
    float rows[12];
    for(int k=0;k<4;k++) {
        rows[k]=(m[k]+m[44]*m[12+k])/640.f;
        rows[4+k]=(m[4+k]+m[45]*m[12+k])/576.f;
        rows[8+k]=m[12+k];
    }
    uint64_t key=h64w(h64w(h64w(3,d->nverts),d->nuniq),d->attr_mask);
    if(d->nuniq && d->vstride) {
        for(int i=0;i<3;i++) {
            uint32_t xyz[3];
            memcpy(xyz,d->verts+4*d->vstride*(i*(d->nuniq-1)/2),sizeof xyz);
            for(int j=0;j<3;j++) key=h64w(key,xyz[j]);
        }
    }
    Pose *best=NULL;
    float cost=1e30f;
    int stored=0;
    for(int i=0;i<16;i++) {
        unsigned idx=(key+i)&4095u;
        Pose *prev=&history[1-(motion_frame&1)][idx], *now=&history[motion_frame&1][idx];
        if(!stored && now->frame!=motion_frame) {
            now->frame=motion_frame; now->key=key; now->used=0;
            memcpy(now->rows,rows,sizeof rows); stored=1;
        }
        if(prev->frame+1!=motion_frame) { if(stored) break; continue; }
        if(prev->key!=key || prev->used) continue;
        float dist=0;
        for(int j=3;j<12;j+=4) dist+=fabsf(rows[j]-prev->rows[j]);
        if(dist<cost) { best=prev; cost=dist; }
    }
    draws++;
    if(best) { best->used=1; matched++; }
    memcpy(out,best?best->rows:rows,sizeof rows);
    // Previous and current pixel positions include the same subpixel
    // offset, so their difference is unjittered, in input pixel units.
    for(int k=0;k<4;k++) {
        out[k]+=inputs.jx/w*out[8+k]; out[k+4]+=inputs.jy/h*out[8+k];
    }
    t[0]=2*inputs.jx/w; t[1]=-2*inputs.jy/h; t[2]=(float)w; t[3]=(float)h;
}
static int reconstruct(unsigned frame,int mirror) {
    if(!dlss_mode || motion_frame!=frame || dlss_failed) return 0;
    inputs.fx=lighting.fx; inputs.fy=lighting.fy; inputs.far_z=lighting.far_z;
    inputs.reset=evaluated_frame+1!=frame || last_camera!=(unsigned)mirror || matched*3<draws;
    inputs.ms=1000.f/60;
    last_camera=mirror;
    ID3D11DeviceContext_OMSetRenderTargets(ctx,0,NULL,NULL);
    if(!ngx_eval(&inputs)) { dlss_failed=1; return 0; }
    if(!evaluated_frame || (trace_dlss && (frame%120==0 || inputs.reset)))
        fprintf(stderr,"[ngx] evaluated %s frame=%u motion=%u/%u reset=%d\n",
            dlss_mode==2?"RR":"SR",frame,matched,draws,inputs.reset);
    evaluated_frame=frame;
    return 1;
}
