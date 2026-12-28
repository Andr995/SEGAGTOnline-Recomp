/* Direct3D 11 renderer for the NV2A model (Windows port of runtime/gpu_metal.m).
 *
 * Supports internal resolution scaling (480p / 720p / 1080p / 1440p / 2160p), 2x/4x MSAA on 3D scene
 * targets, render-target texture aliasing with pixel-shader channel swizzling, HQ bicubic bloom
 * upsampling, depth clamping for z-fail stencil shadow volumes, async D3D11 event-query fences, and
 * lazy 1x guest-RAM synchronization.
 */
#define COBJMACROS
#include "win_compat.h"
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"
#include "draw_profile.h"
#include "nv2a.h"
#include "rt.h"
#include "input.h"
#include "paths.h"
#include "race_fx.h"
#include "dxr.h"
#include "d3d12_host.h"
static int use_dxr, dlss_mode, requested_dlss;
extern int display_filters_enabled(void);

static int gscale = 9;                                      /* 4 = 1x (480p), 6 = 720p, 9 = 1080p, 12 = 1440p, 18 = 2160p */
static const int res_quarters[5] = { 4, 6, 9, 12, 18 };
#define SCL(x) ((((x) * gscale) + 2) / 4)
int gpu_widescreen(void);
/* The console presents an anamorphic 640x480 framebuffer. Scale its X
 * coordinates independently, keeping render-to-texture maps square. */
static int reduced(unsigned w,unsigned h) { return dlss_mode && w==640 && h==576; }
static unsigned dlss_extent(unsigned n) {
    return requested_dlss==3 ? (n+1)/2 : (n*2+1)/3;
}
static unsigned scaled_y(unsigned y,unsigned w,unsigned h) {
    return reduced(w,h) ? dlss_extent(SCL(y)) : SCL(y);
}
static inline uint32_t scaled_x(uint32_t x, uint32_t w, uint32_t h) {
    if (reduced(w,h)) return dlss_extent(gpu_widescreen() ? (x*gscale+1)/3 : SCL(x));
    if (w == 640 && (h == 480 || h == 576) && gscale > 4 && gpu_widescreen())
        return (x * gscale + 1) / 3;
    return SCL(x);
}

static int q_bloomhq;
static int gmsaa = 1;
static int ganiso = 16;

static int aniso_from_preset(int p) {
    if (p <= 0) return 1;
    if (p == 1) return 4;
    if (p == 2) return 8;
    return 16;
}
static int msaa_from_aa_setting(int aa) {
    if (aa == 2) return 2;
    if (aa == 3 || aa == 5) return 4;
    if (aa == 4 || aa == 6) return 8;
    return 1;
}

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static char adapter_desc_str[128] = "Direct3D 11";
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;

/* Utility shaders & constant buffers */
static ID3D11VertexShader *util_vs;
static ID3D11PixelShader  *util_copy_ps, *util_fill_ps;
static ID3D11SamplerState *lin_clamp_smp;
static ID3D11BlendState   *opaque_bs;
static ID3D11DepthStencilState *disabled_dss;
static ID3D11RasterizerState   *util_rs, *util_scissor_rs;
static ID3D11Buffer *cb_vs_consts, *cb_vs_surf, *cb_vs_vk, *cb_ps_consts, *cb_util_fill;
static ID3D11DeviceContext1 *ctx1;
static ID3D11Buffer *cb_ring;
enum { CB_RING_SIZE=8<<20 };
static ID3D11Texture2D *white_tex;
static ID3D11ShaderResourceView *white_srv;

/* Dynamic geometry ring buffers */
#define VRING_VERTS_BYTES (32u << 20)
#define VRING_IDX_BYTES   (16u << 20)
static ID3D11Buffer *vbuf_ring, *ibuf_ring;
static ID3D11ShaderResourceView *vbuf_srv;
static size_t vbuf_off, ibuf_off;
static int can_no_overwrite_srv;

/* Async GPU fences (D3D11_QUERY_EVENT) */
typedef struct { uint64_t seq; uint32_t addr, value; } Fence;
static Fence fences[4096];
static int nfences;
static pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;

#define QPOOL_MAX 256
typedef struct { uint64_t seq; ID3D11Query *q; int active; } FenceQuery;
static FenceQuery fqueries[QPOOL_MAX];
static ID3D11Query *free_queries[QPOOL_MAX];
static int nfree_queries;
static uint64_t cur_seq = 1, done_seq = 0;
static int draws_unflushed;

uint64_t gpu_wait_n[8], gpu_wait_ns[8];

/* Render targets */
typedef struct {
    uint32_t addr, pitch, w, h;
    ID3D11Texture2D *tex1x, *staging, *hi, *ms;
    ID3D11RenderTargetView *rtv1x, *hi_rtv, *ms_rtv;
    ID3D11ShaderResourceView *srv1x, *hi_srv;
    int written, dirty, stale, scale, ms_stale;
    uint32_t guest_format;
    ID3D11Texture2D *snapshot;
    ID3D11ShaderResourceView *snapshot_srv;
    uint64_t face_revision, last_use;
} Target;
static uint64_t surface_clock;
static uint64_t face_epoch;
static void mark_face(Target *tg) {
    if ((tg->guest_format & 15) == 3) tg->face_revision = ++face_epoch;
}
static Target targets[64];
static int ntargets;
static Target *active_ms_target;

/* ---- hashing ---- */
static uint64_t h64(const void *p, size_t n, uint64_t h) {
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 1099511628211ull; h ^= h >> 29; }
    for (; n; n--, b++) h = (h ^ *b) * 1099511628211ull;
    return h;
}
static uint64_t hash_mem(const uint8_t *p, size_t n) {
    uint64_t h0 = 1469598103934665603ull, h1 = h0 ^ 0x9E3779B97F4A7C15ull, h2 = h0 ^ 0xC2B2AE3D27D4EB4Full, h3 = h0 ^ 0x165667B19E3779F9ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t a, b, c, d;
        memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); memcpy(&c, p + i + 16, 8); memcpy(&d, p + i + 24, 8);
        h0 = (h0 ^ a) * 1099511628211ull; h1 = (h1 ^ b) * 1099511628211ull; h2 = (h2 ^ c) * 1099511628211ull; h3 = (h3 ^ d) * 1099511628211ull;
        h0 ^= h0 >> 29; h1 ^= h1 >> 29; h2 ^= h2 >> 29; h3 ^= h3 >> 29;
    }
    return h64(p + i, n - i, h0 ^ (h1 * 31) ^ (h2 * 131) ^ (h3 * 1031));
}
static uint64_t h64w(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull * 0x9E3779B97F4A7C15ull + (v >> 17); }

/* ---- caches ---- */
#define VS_CACHE_SZ  1024
#define PS_CACHE_SZ  2048
#define ST_CACHE_SZ  512
#define TEX_CACHE_SZ 2048
#define DEP_CACHE_SZ 64

static struct { uint64_t k; ID3D11VertexShader *vs; } vs_cache[VS_CACHE_SZ];
static struct { uint64_t k; ID3D11PixelShader  *ps; } ps_cache[PS_CACHE_SZ];
static struct { uint64_t k; ID3D11BlendState   *bs; } bs_cache[ST_CACHE_SZ];
static struct { uint64_t k; ID3D11DepthStencilState *ds; } ds_cache[ST_CACHE_SZ];
static struct { uint64_t k; ID3D11RasterizerState   *rs; } rs_cache[ST_CACHE_SZ];
static struct { uint64_t k; ID3D11SamplerState      *ss; } ss_cache[ST_CACHE_SZ];
static struct {
    uint64_t k, hash;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    uint32_t age, frame, tile[DXR_TILE*DXR_TILE];
} tex_cache[TEX_CACHE_SZ];
static uint32_t tex_clock;
static struct { uint64_t k, last_use; uint32_t addr; ID3D11Texture2D *tex; ID3D11DepthStencilView *dsv; ID3D11ShaderResourceView *srv; } dep_cache[DEP_CACHE_SZ];
static ID3D11PixelShader *race_ps[2];
static ID3D11Buffer *race_cb;
static struct {
    float width, height, far_z;
    uint32_t flags;
    float fx, fy;
    uint32_t quality, debug;
} lighting;

#include "temporal.h"

static void release_depth(int i) {
    if (dep_cache[i].srv) ID3D11ShaderResourceView_Release(dep_cache[i].srv);
    if (dep_cache[i].dsv) ID3D11DepthStencilView_Release(dep_cache[i].dsv);
    if (dep_cache[i].tex) ID3D11Texture2D_Release(dep_cache[i].tex);
    memset(&dep_cache[i], 0, sizeof dep_cache[i]);
}
static void clear_depth_cache(void) {
    for (int i = 0; i < DEP_CACHE_SZ; i++) release_depth(i);
}

static ID3D11Buffer *make_cbuffer(UINT bytes) {
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = (bytes + 15u) & ~15u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *b = NULL;
    ID3D11Device_CreateBuffer(dev, &bd, NULL, &b);
    return b;
}
static void update_cbuffer(ID3D11Buffer *b, const void *data, size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)b, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, data, bytes);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)b, 0);
    }
}

/* D3D11On12 pays for each buffer rename. Append all updated blocks with
 * one map. Each bound range must start and end on a 256 byte boundary. */
static int stream_constants(const void *vs, const void *surf, const void *vk, const PshConsts *ps,
                            int new_vs, int new_surf, int new_ps) {
    static UINT next, offsets[4];
    const void *data[]={vs,surf,vk,ps};
    const UINT bytes[]={192*16,32,21*16,sizeof *ps};
    UINT counts[4];
    int dirty[]={new_vs,new_surf,1,new_ps};
    if (next+8192>CB_RING_SIZE) next=0;
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource*)cb_ring,0,
            next ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD,0,&map))) return 0;
    UINT pos=next;
    for (int i=0;i<4;i++) {
        counts[i]=((bytes[i]+255)&~255u)/16;
        if (next && !dirty[i]) continue;
        memcpy((BYTE*)map.pData+pos,data[i],bytes[i]);
        offsets[i]=pos/16;
        pos+=counts[i]*16;
    }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource*)cb_ring,0);
    next=pos;
    ID3D11Buffer *bufs[]={cb_ring,cb_ring,cb_ring};
    ID3D11DeviceContext1_VSSetConstantBuffers1(ctx1,0,3,bufs,offsets,counts);
    ID3D11DeviceContext1_PSSetConstantBuffers1(ctx1,0,1,bufs,offsets+3,counts+3);
    return 1;
}

static int compile_hlsl(const char *src, const char *entry, const char *target, ID3DBlob **blob_out) {
    ID3DBlob *err = NULL;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, flags, 0, blob_out, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "stw: HLSL %s compile failed (%#lx): %s\n", target, (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "unknown");
        if (getenv("STW_DUMPSHADER")) fprintf(stderr, "%s\n", src);
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    if (err) ID3D10Blob_Release(err);
    return 1;
}

static int supports_msaa(int count) {
    if (count <= 1) return 1;
    UINT q1 = 0, q2 = 0;
    if (FAILED(ID3D11Device_CheckMultisampleQualityLevels(dev, DXGI_FORMAT_B8G8R8A8_UNORM, count, &q1)) || q1 == 0) return 0;
    if (FAILED(ID3D11Device_CheckMultisampleQualityLevels(dev, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, count, &q2)) || q2 == 0) return 0;
    return 1;
}

static int gpu_ready(void) {
    if (dev) return 1;
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL fl_out;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (getenv("STW_D3DDEBUG")) flags |= D3D11_CREATE_DEVICE_DEBUG;
    HRESULT hr=E_FAIL;
    if (getenv("STW_DX12") ? atoi(getenv("STW_DX12")) : stw_settings_get().dx12) {
        hr=host12_start(flags,&dev,&ctx);
        if (FAILED(hr)) fprintf(stderr,"[host12] unavailable (%#lx), using D3D11\n",(unsigned long)hr);
    }
    if (FAILED(hr)) hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, fls, 2,
                                   D3D11_SDK_VERSION, &dev, &fl_out, &ctx);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, flags & ~D3D11_CREATE_DEVICE_DEBUG, fls, 2,
                               D3D11_SDK_VERSION, &dev, &fl_out, &ctx);
    }
    if (FAILED(hr) || !dev) {
        fprintf(stderr, "stw: D3D11CreateDevice failed (%#lx)\n", (unsigned long)hr);
        return 0;
    }
    {
        IDXGIDevice *dxgi_dev = NULL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxgi_dev))) {
            IDXGIAdapter *ad = NULL;
            if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_dev, &ad))) {
                DXGI_ADAPTER_DESC desc;
                if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc))) {
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adapter_desc_str, sizeof adapter_desc_str, NULL, NULL);
                }
                IDXGIAdapter_Release(ad);
            }
            IDXGIDevice_Release(dxgi_dev);
        }
    }
    {
        D3D11_FEATURE_DATA_D3D11_OPTIONS opts;
        memset(&opts, 0, sizeof opts);
        if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(dev, D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof opts)))
            can_no_overwrite_srv = opts.MapNoOverwriteOnDynamicBufferSRV != 0;
        if (host12_queue()) fprintf(stderr,"[host12] upload support srv=%d cb=%d offsets=%d\n",
            can_no_overwrite_srv,opts.MapNoOverwriteOnDynamicConstantBuffer,opts.ConstantBufferOffsetting);
        if (host12_queue() && opts.MapNoOverwriteOnDynamicConstantBuffer && opts.ConstantBufferOffsetting &&
            SUCCEEDED(ID3D11DeviceContext_QueryInterface(ctx,&IID_ID3D11DeviceContext1,(void**)&ctx1)))
            cb_ring=make_cbuffer(CB_RING_SIZE);
    }

    /* White fallback 1x1 texture */
    {
        uint32_t w = 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd = { &w, 4, 4 };
        ID3D11Device_CreateTexture2D(dev, &td, &sd, &white_tex);
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)white_tex, NULL, &white_srv);
    }

    /* Dynamic vertex SRV ring + index ring */
    {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = can_no_overwrite_srv ? VRING_VERTS_BYTES : (4u << 20);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Device_CreateBuffer(dev, &bd, NULL, &vbuf_ring);

        D3D11_SHADER_RESOURCE_VIEW_DESC svd;
        memset(&svd, 0, sizeof svd);
        svd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        svd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        svd.Buffer.FirstElement = 0;
        svd.Buffer.NumElements = bd.ByteWidth / 16;
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)vbuf_ring, &svd, &vbuf_srv);

        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = VRING_IDX_BYTES;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Device_CreateBuffer(dev, &bd, NULL, &ibuf_ring);
    }

    cb_vs_consts = make_cbuffer(192 * 16);
    cb_vs_surf   = make_cbuffer(32);
    cb_vs_vk     = make_cbuffer(21 * 16);
    cb_ps_consts = make_cbuffer(sizeof(PshConsts));
    cb_util_fill = make_cbuffer(16);

    /* Utility shaders */
    static const char *util_hlsl =
        "struct UV { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "UV u_vs(uint vid : SV_VertexID) {\n"
        "  float2 p = float2((vid << 1) & 2, vid & 2);\n"
        "  UV o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
        "}\n"
        "Texture2D<float4> utex : register(t0);\n"
        "SamplerState usmp : register(s0);\n"
        "float4 u_copy(UV pin) : SV_Target { return utex.Sample(usmp, pin.uv); }\n"
        "cbuffer FillCB : register(b0) { float4 fill_col; };\n"
        "float4 u_fill(UV pin) : SV_Target { return fill_col; }\n";
    ID3DBlob *b = NULL;
    if (!compile_hlsl(util_hlsl, "u_vs", "vs_5_0", &b)) exit(1);
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &util_vs);
    ID3D10Blob_Release(b);
    if (!compile_hlsl(util_hlsl, "u_copy", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &util_copy_ps);
    ID3D10Blob_Release(b);
    if (!compile_hlsl(util_hlsl, "u_fill", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &util_fill_ps);
    ID3D10Blob_Release(b);

    {
        D3D11_SAMPLER_DESC sd;
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ID3D11Device_CreateSamplerState(dev, &sd, &lin_clamp_smp);
    }
    {
        D3D11_BLEND_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ID3D11Device_CreateBlendState(dev, &bd, &opaque_bs);
    }
    {
        D3D11_DEPTH_STENCIL_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.DepthEnable = FALSE;
        dd.StencilEnable = FALSE;
        ID3D11Device_CreateDepthStencilState(dev, &dd, &disabled_dss);
    }
    {
        D3D11_RASTERIZER_DESC rd;
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ID3D11Device_CreateRasterizerState(dev, &rd, &util_rs);
        rd.ScissorEnable = TRUE;
        ID3D11Device_CreateRasterizerState(dev, &rd, &util_scissor_rs);
    }

    if (getenv("STW_RES")) { int v = atoi(getenv("STW_RES")); if (v >= 0 && v <= 4) gscale = res_quarters[v]; }
    else if (getenv("STW_SCALE")) { int v = atoi(getenv("STW_SCALE")); if (v >= 1 && v <= 4) gscale = 4 * v; }
    {
        StwSettings qs = stw_settings_get();
        lighting.flags = qs.race_fx;
        lighting.quality = qs.race_quality;
        lighting.debug = getenv("STW_FX_DEBUG") != NULL;
        if (getenv("STW_DXR_DEBUG")) lighting.debug=2;
        if (getenv("STW_GI_DEBUG")) lighting.debug=3;
        if (getenv("STW_RACE_FX")) lighting.flags = atoi(getenv("STW_RACE_FX")) & RACE_ALL;
        if (getenv("STW_RACE_QUALITY")) lighting.quality = (unsigned)atoi(getenv("STW_RACE_QUALITY")) % 3;
        race_cb = make_cbuffer(sizeof lighting);
        for (int ms = 0; ms <= 1; ms++) {
            char src[sizeof race_shader + 128];
            snprintf(src, sizeof src, "%s%s", ms ?
                "#define MULTISAMPLE\nTexture2DMS<float> depthMap : register(t1);\n" :
                "Texture2D<float> depthMap : register(t1);\n", race_shader);
            if (compile_hlsl(src, "racePS", "ps_5_0", &b)) {
                ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &race_ps[ms]);
                ID3D10Blob_Release(b);
            }
        }
        q_bloomhq = getenv("STW_BLOOMHQ") ? atoi(getenv("STW_BLOOMHQ")) != 0 : qs.bloom_hq;
        ganiso = getenv("STW_ANISO") ? atoi(getenv("STW_ANISO")) : aniso_from_preset(qs.aniso);
        if (ganiso < 1) ganiso = 1;
        if (ganiso > 16) ganiso = 16;
        int aa = getenv("STW_AA") ? atoi(getenv("STW_AA")) : qs.aa;
        gmsaa = msaa_from_aa_setting(aa);
        if (getenv("STW_MSAA")) {
            int m = atoi(getenv("STW_MSAA"));
            gmsaa = m >= 8 ? 8 : m >= 4 ? 4 : m >= 2 ? 2 : 1;
        }
        if (gmsaa >= 8 && !supports_msaa(8)) gmsaa = 4;
        if (gmsaa >= 4 && !supports_msaa(4)) gmsaa = 2;
        if (gmsaa >= 2 && !supports_msaa(2)) gmsaa = 1;
        int rt = getenv("STW_DXR") ? atoi(getenv("STW_DXR")) : qs.ray_tracing;
        if (rt && race_cb && race_ps[0] && race_ps[1]) use_dxr=dxr_start(dev,ctx);
        requested_dlss=getenv("STW_DLSS") ? atoi(getenv("STW_DLSS")) : qs.dlss;
        paths_enabled=getenv("STW_PATH") ? atoi(getenv("STW_PATH")) : qs.path_tracing;
        configure_ng();
        dxr_path_mode(paths_enabled,dlss_mode==2);
    }
    return 1;
}

int gpu_d3d11_shared(void **out_dev, void **out_ctx) {
    pthread_mutex_lock(&gpu_lock);
    int ok = gpu_ready();
    if (ok) { *out_dev = dev; *out_ctx = ctx; }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}
/* The presenter and utility passes share the immediate context. Cache only
 * bindings made by consecutive game draws, while the context owns them. */
static struct {
    int valid;
    ID3D11RenderTargetView *rtv,*velocity;
    ID3D11DepthStencilView *dsv;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11SamplerState *smps[5];
    ID3D11ShaderResourceView *srvs[4];
    D3D11_PRIMITIVE_TOPOLOGY topology;
    D3D11_VIEWPORT viewport;
    D3D11_RECT scissor;
    ID3D11RasterizerState *rs;
    ID3D11DepthStencilState *ds;
    UINT stencil;
    ID3D11BlendState *blend;
    float factor[4];
} bound;
void gpu_d3d11_lock(void)   { pthread_mutex_lock(&gpu_lock); bound.valid = 0; }
void gpu_d3d11_unlock(void) { pthread_mutex_unlock(&gpu_lock); }
const char *gpu_adapter_name(void) { return adapter_desc_str; }

/* ---- pass boundaries, fences & synchronization ---- */
static void unbind_ps_srvs(void) {
    bound.valid = 0;
    ID3D11ShaderResourceView *nulls[4] = { NULL, NULL, NULL, NULL };
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 4, nulls);
}
static void end_pass(void) {
    if (active_ms_target && active_ms_target->ms && active_ms_target->hi) {
        bound.valid = 0;
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
        ID3D11DeviceContext_ResolveSubresource(ctx, (ID3D11Resource *)active_ms_target->hi, 0,
                                               (ID3D11Resource *)active_ms_target->ms, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        active_ms_target = NULL;
    }
}

static void fence_drain(uint64_t upto) {
    pthread_mutex_lock(&fence_lock);
    int i = 0;
    for (; i < nfences && fences[i].seq <= upto; i++)
        __atomic_store_n((uint32_t *)(G + fences[i].addr), fences[i].value, __ATOMIC_RELEASE);
    if (i > 0) {
        memmove(fences, fences + i, (size_t)(nfences - i) * sizeof *fences);
        nfences -= i;
    }
    pthread_mutex_unlock(&fence_lock);
}

static ID3D11Query *alloc_query(void) {
    if (nfree_queries > 0) return free_queries[--nfree_queries];
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
    ID3D11Query *q = NULL;
    ID3D11Device_CreateQuery(dev, &qd, &q);
    return q;
}

static void poll_queries_locked(int wait_all) {
    if (!ctx) return;
    if (host12_queue()) {
        if (nfences) {
            done_seq=host12_completed(wait_all ? fences[nfences-1].seq : 0);
            if (done_seq>=fences[0].seq) fence_drain(done_seq);
        }
        return;
    }
    uint64_t highest = done_seq;
    for (int i = 0; i < QPOOL_MAX; i++) {
        if (!fqueries[i].active) continue;
        BOOL ok = FALSE;
        HRESULT hr;
        for (;;) {
            hr = ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)fqueries[i].q, &ok, sizeof ok,
                                             wait_all ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_OK && ok) {
                if (fqueries[i].seq > highest) highest = fqueries[i].seq;
                if (nfree_queries < QPOOL_MAX) free_queries[nfree_queries++] = fqueries[i].q;
                else ID3D11Query_Release(fqueries[i].q);
                fqueries[i].active = 0;
                fqueries[i].q = NULL;
                break;
            }
            if (!wait_all) break;
            YieldProcessor();
        }
    }
    if (highest > done_seq) done_seq = highest;
    fence_drain(wait_all ? UINT64_MAX : done_seq);
}

void gpu_poll_fences(void) {
    pthread_mutex_lock(&fence_lock);
    int pend = nfences > 0;
    pthread_mutex_unlock(&fence_lock);
    if (!pend) return;
    if (pthread_mutex_trylock(&gpu_lock) == 0) {
        poll_queries_locked(0);
        pthread_mutex_unlock(&gpu_lock);
    }
}

static void resolve_all(void);
static void flush_locked(int wait) {
    if (!ctx) return;
    end_pass();
    if (wait) {
        ID3D11Query *q = alloc_query();
        if (q) {
            ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)q);
            ID3D11DeviceContext_Flush(ctx);
            BOOL ok = FALSE;
            while (ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)q, &ok, sizeof ok, 0) != S_OK || !ok)
                YieldProcessor();
            if (nfree_queries < QPOOL_MAX) free_queries[nfree_queries++] = q;
            else ID3D11Query_Release(q);
        } else {
            ID3D11DeviceContext_Flush(ctx);
        }
        poll_queries_locked(1);
        done_seq = cur_seq;
        for (int i = 0; i < ntargets; i++) targets[i].written = 0;
    } else {
        ID3D11DeviceContext_Flush(ctx);
        poll_queries_locked(0);
    }
    draws_unflushed = 0;
}

static void wait_gpu_ex(int why, int resolve) {
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    if (resolve) resolve_all();
    flush_locked(1);
    clock_gettime(CLOCK_MONOTONIC, &b);
    gpu_wait_n[why]++; gpu_wait_ns[why] += (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ull + (b.tv_nsec - a.tv_nsec);
}
static void wait_gpu(int why) { wait_gpu_ex(why, why == 1 || why == 2); }

void gpu_fence(uint32_t addr, uint32_t value) {
    static int defer = -1;
    if (defer < 0) defer = getenv("STW_SYNCFENCE") == NULL;
    pthread_mutex_lock(&gpu_lock);
    if (!dev || !defer) {
        if (dev) wait_gpu(0);
        __atomic_store_n((uint32_t *)(G + addr), value, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&gpu_lock);
        return;
    }
    poll_queries_locked(0);
    if (host12_queue()) {
        if (nfences>=4096) poll_queries_locked(1);
        /* A progress marker orders draws but does not sample the image.
         * Keep drawing into MSAA across markers. Sampling, scanout and
         * readback resolve it before accessing the single-sample copy. */
        ID3D11DeviceContext_Flush(ctx);
        draws_unflushed=0;
        uint64_t seq=++cur_seq;
        if (nfences<4096 && SUCCEEDED(host12_signal(seq))) {
            pthread_mutex_lock(&fence_lock);
            fences[nfences++]=(Fence){seq,addr,value};
            pthread_mutex_unlock(&fence_lock);
        } else {
            wait_gpu(0);
            __atomic_store_n((uint32_t*)(G+addr),value,__ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&gpu_lock);
        return;
    }
    int slot = -1;
    for (int i = 0; i < QPOOL_MAX; i++) if (!fqueries[i].active) { slot = i; break; }
    if (nfences >= 4096 || slot < 0) {
        wait_gpu(0);
        for (int i = 0; i < QPOOL_MAX; i++) if (!fqueries[i].active) { slot = i; break; }
    }
    uint64_t seq = ++cur_seq;
    end_pass();
    ID3D11Query *q = (slot >= 0) ? alloc_query() : NULL;
    if (q) {
        ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)q);
        ID3D11DeviceContext_Flush(ctx);
        fqueries[slot].seq = seq;
        fqueries[slot].q = q;
        fqueries[slot].active = 1;
        pthread_mutex_lock(&fence_lock);
        fences[nfences++] = (Fence){ seq, addr, value };
        pthread_mutex_unlock(&fence_lock);
        draws_unflushed = 0;
    } else {
        wait_gpu(0);
        __atomic_store_n((uint32_t *)(G + addr), value, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&gpu_lock);
}

void gpu_wait_idle(void) {
    pthread_mutex_lock(&gpu_lock);
    if (dev) wait_gpu_ex(1, 0);
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_sync_fences(void) {
    pthread_mutex_lock(&fence_lock);
    uint64_t pending = nfences ? fences[nfences - 1].seq : 0;
    pthread_mutex_unlock(&fence_lock);
    if (pending && host12_queue()) {
        /* Wait for the markers already submitted at interrupt time. Do not
         * block the render thread or include newer work in this wait. Only
         * the D3D12 fence itself can be queried outside the context lock. */
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        uint64_t completed = host12_completed(pending);
        pthread_mutex_lock(&gpu_lock);
        if (completed > done_seq) done_seq = completed;
        if (nfences && done_seq >= fences[0].seq) fence_drain(done_seq);
        clock_gettime(CLOCK_MONOTONIC, &b);
        gpu_wait_n[3]++;
        gpu_wait_ns[3] += (b.tv_sec - a.tv_sec) * 1000000000ll + b.tv_nsec - a.tv_nsec;
        pthread_mutex_unlock(&gpu_lock);
    } else if (pending) gpu_wait_idle();
}
void gpu_sync(void) {
    pthread_mutex_lock(&gpu_lock);
    if (dev) wait_gpu(1);
    pthread_mutex_unlock(&gpu_lock);
}

/* ---- render targets ---- */
static Target *find_target(uint32_t addr) {
    for (int i = 0; i < ntargets; i++) if (targets[i].addr == addr && targets[i].tex1x) {
        targets[i].last_use = ++surface_clock;
        return &targets[i];
    }
    return NULL;
}

static void release_target_gpu(Target *tg, int keep_1x) {
    if (active_ms_target == tg) active_ms_target = NULL;
    if (tg->snapshot_srv) { ID3D11ShaderResourceView_Release(tg->snapshot_srv); tg->snapshot_srv = NULL; }
    if (tg->snapshot) { ID3D11Texture2D_Release(tg->snapshot); tg->snapshot = NULL; }
    if (tg->ms_rtv) { ID3D11RenderTargetView_Release(tg->ms_rtv); tg->ms_rtv = NULL; }
    if (tg->ms)     { ID3D11Texture2D_Release(tg->ms); tg->ms = NULL; }
    if (tg->hi && tg->hi != tg->tex1x) {
        if (tg->hi_rtv) ID3D11RenderTargetView_Release(tg->hi_rtv);
        if (tg->hi_srv) ID3D11ShaderResourceView_Release(tg->hi_srv);
        ID3D11Texture2D_Release(tg->hi);
    }
    tg->hi = NULL; tg->hi_rtv = NULL; tg->hi_srv = NULL;
    if (!keep_1x) {
        if (tg->rtv1x)   { ID3D11RenderTargetView_Release(tg->rtv1x); tg->rtv1x = NULL; }
        if (tg->srv1x)   { ID3D11ShaderResourceView_Release(tg->srv1x); tg->srv1x = NULL; }
        if (tg->tex1x)   { ID3D11Texture2D_Release(tg->tex1x); tg->tex1x = NULL; }
        if (tg->staging) { ID3D11Texture2D_Release(tg->staging); tg->staging = NULL; }
    }
}

static void blit_copy(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst, uint32_t dst_w, uint32_t dst_h) {
    end_pass();
    unbind_ps_srvs();
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &dst, NULL);
    D3D11_VIEWPORT vp = { 0.f, 0.f, (float)dst_w, (float)dst_h, 0.f, 1.f };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, util_rs);
    ID3D11DeviceContext_OMSetBlendState(ctx, opaque_bs, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, disabled_dss, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, util_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, util_copy_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &src);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &lin_clamp_smp);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    unbind_ps_srvs();
    draws_unflushed++;
}

static uint32_t deposit(uint32_t v, uint32_t mask);
static void swizzle_masks(uint32_t w, uint32_t h, uint32_t *mx, uint32_t *my);
static uint32_t *decode_level(const GpuTex *t, uint32_t addr, uint32_t w, uint32_t h);

/* Xbox offscreen buffers can be RGB565 in Morton order. The D3D texture
 * always uses BGRA8, so its row size cannot be used as the guest pitch. */
static void upload_1x_from_ram(Target *tg) {
    if (!tg->tex1x) return;
    if (tg->guest_format) {
        GpuTex src = {0};
        src.swizzled = (tg->guest_format & 0xf00) == 0x200;
        src.pitch = tg->pitch;
        src.format = tg->guest_format == 11 ? 0x13 :
            (tg->guest_format & 15) == 3 ? (src.swizzled ? 5 : 0x11) : (src.swizzled ? 3 : 0x1c);
        uint32_t *pixels = decode_level(&src, tg->addr, tg->w, tg->h);
        if (!pixels) return;
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tg->tex1x, 0, NULL, pixels, tg->w * 4, 0);
        free(pixels);
    } else {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tg->tex1x, 0, NULL, G + tg->addr, tg->pitch, 0);
    }
    if (tg->hi && tg->hi != tg->tex1x)
        blit_copy(tg->srv1x, tg->hi_rtv, scaled_x(tg->w, tg->w, tg->h), scaled_y(tg->h,tg->w,tg->h));
}

static void resolve_target(Target *tg) {
    if (!tg->dirty || !tg->hi || !tg->staging) return;
    end_pass();
    if (tg->hi != tg->tex1x)
        blit_copy(tg->hi_srv, tg->rtv1x, tg->w, tg->h);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)tg->staging, (ID3D11Resource *)tg->tex1x);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)tg->staging, 0, D3D11_MAP_READ, 0, &ms))) {
        uint32_t mx = 0, my = 0, fmt = tg->guest_format & 15;
        int swz = (tg->guest_format & 0xf00) == 0x200;
        if (swz) swizzle_masks(tg->w, tg->h, &mx, &my);
        for (uint32_t y = 0; y < tg->h; y++) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)ms.pData + (size_t)y * ms.RowPitch);
            uint8_t *dst = G + tg->addr + (size_t)y * tg->pitch;
            if (!fmt) { memcpy(dst, row, (size_t)tg->w * 4); continue; }
            for (uint32_t x = 0; x < tg->w; x++) {
                uint32_t p = row[x];
                if (fmt == 11) { dst[x] = (uint8_t)p; continue; }
                uint16_t rgb = fmt == 3 ? ((p >> 8) & 0xf800) | ((p >> 5) & 0x7e0) | ((p >> 3) & 31)
                    : ((p >> 9) & 0x7c00) | ((p >> 6) & 0x3e0) | ((p >> 3) & 31) | (fmt == 2 ? 0x8000 : 0);
                uint8_t *out = swz ? G + tg->addr + 2 * (deposit(x, mx) + deposit(y, my)) : dst + 2 * x;
                memcpy(out, &rgb, 2);
            }
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)tg->staging, 0);
    }
    tg->dirty = 0;
    tg->written = 0;
}
static void resolve_all(void) { for (int i = 0; i < ntargets; i++) resolve_target(&targets[i]); }

static Target *ensure_color_target(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t surface) {
    uint32_t fmt = surface & 15;
    if (fmt >= 1 && fmt <= 3) {
        if ((surface & 0xf00) == 0x200 && !(width & (width - 1)) && !(height & (height - 1))) fmt |= 0x200;
    } else if (fmt != 11) fmt = 0;
    if (pitch < width * (fmt == 11 ? 1 : fmt ? 2 : 4)) return NULL;
    Target *tg = find_target(addr);
    /* Each reflection face is cleared through a pitch surface and drawn
     * through a swizzled RGB565 surface at the same address. Both use the
     * same logical D3D texture. Only guest RAM transfers need the layout. */
    if (tg && (fmt & 15) == 3 && (tg->guest_format ^ fmt) == 0x200 &&
        tg->w == width && tg->h == height && tg->pitch == pitch && pitch == width * 2)
        tg->guest_format = fmt;
    if (tg && tg->hi && tg->guest_format == fmt && tg->pitch == pitch && tg->w == width && tg->h == height && tg->scale == gscale) {
        if (tg->stale) {
            upload_1x_from_ram(tg);
            tg->stale = 0;
            tg->ms_stale = 1;
        }
        return tg;
    }
    if (tg) {
#ifdef STW_PROFILE
        if (nv2a_racing() && nv2a_frame_count() % 60 == 0)
            fprintf(stderr, "[resize] %x %ux%u/%u fmt %x -> %ux%u/%u fmt %x dirty=%d\n",
                addr,tg->w,tg->h,tg->pitch,tg->guest_format,width,height,pitch,fmt,tg->dirty);
#endif
        resolve_target(tg);
        release_target_gpu(tg, 0);
    } else {
        /* Recycle a retired slot before growing the table. On a full table
         * avoid thrashing slot zero on every alternating draw. */
        int i = 0;
        while (i < ntargets && targets[i].tex1x) ++i;
        if (i == 64) {
            i = 0;
            for (int j = 1; j < ntargets; ++j)
                if (targets[j].last_use < targets[i].last_use) i = j;
#ifdef STW_PROFILE
            if (nv2a_racing() && nv2a_frame_count() % 60 == 0)
                fprintf(stderr, "[evict] %x %ux%u/%u fmt %x replaces %x\n",addr,width,height,pitch,fmt,targets[i].addr);
#endif
            resolve_target(&targets[i]);
            release_target_gpu(&targets[i], 0);
        } else if (i == ntargets) ++ntargets;
        tg = &targets[i];
        memset(tg, 0, sizeof *tg);
        tg->last_use = ++surface_clock;
    }

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tg->tex1x))) return NULL;
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tg->tex1x, NULL, &tg->rtv1x);
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tg->tex1x, NULL, &tg->srv1x);

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(dev, &td, NULL, &tg->staging);

    if (gscale > 4) {
        memset(&td, 0, sizeof td);
        td.Width = scaled_x(width, width, height); td.Height = scaled_y(height,width,height); td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tg->hi))) {
            release_target_gpu(tg, 0);
            return NULL;
        }
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tg->hi, NULL, &tg->hi_rtv);
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tg->hi, NULL, &tg->hi_srv);
    } else {
        tg->hi = tg->tex1x;
        tg->hi_rtv = tg->rtv1x;
        tg->hi_srv = tg->srv1x;
    }

    tg->addr = addr; tg->pitch = pitch; tg->w = width; tg->h = height; tg->guest_format = fmt;
    tg->scale = gscale; tg->ms_stale = 1; tg->written = 0; tg->dirty = 0; tg->stale = 0;
    mark_face(tg);
    upload_1x_from_ram(tg);
    return tg;
}

static inline int ms_on(uint32_t w, uint32_t h) { return !reduced(w,h) && gmsaa > 1 && w >= 640 && h >= 480; }

static ID3D11RenderTargetView *ensure_ms(Target *tg) {
    uint32_t hw = scaled_x(tg->w, tg->w, tg->h), hh = scaled_y(tg->h,tg->w,tg->h);
    if (!tg->ms) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = hw; td.Height = hh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = gmsaa;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tg->ms))) return NULL;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tg->ms, NULL, &tg->ms_rtv);
        tg->ms_stale = 1;
    }
    if (tg->ms_stale) {
        blit_copy(tg->hi_srv, tg->ms_rtv, hw, hh);
        tg->ms_stale = 0;
    }
    return tg->ms_rtv;
}

static ID3D11DepthStencilView *depth_target(uint32_t addr, uint32_t w, uint32_t h, int create) {
    int ms = ms_on(w, h);
    uint32_t sw = scaled_x(w, w, h), sh = scaled_y(h,w,h);
    uint64_t key = h64w(h64w(h64w(h64w(2, addr), sw), sh), ms ? gmsaa : 1);
    int free_i = -1;
    for (int i = 0; i < DEP_CACHE_SZ; i++) {
        if (dep_cache[i].tex && dep_cache[i].k == key) {
            dep_cache[i].last_use = ++surface_clock;
            return dep_cache[i].dsv;
        }
        if (!dep_cache[i].tex && free_i < 0) free_i = i;
    }
    if (!create) return NULL;
    if (free_i < 0) {
        free_i = 0;
        for (int j = 1; j < DEP_CACHE_SZ; ++j)
            if (dep_cache[j].last_use < dep_cache[free_i].last_use) free_i = j;
        release_depth(free_i);
    }
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = sw; td.Height = sh; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    td.SampleDesc.Count = ms ? gmsaa : 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tex = NULL;
    ID3D11DepthStencilView *dsv = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex))) return NULL;
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd;
        memset(&dsvd, 0, sizeof dsvd);
        dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvd.ViewDimension = ms ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
        ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)tex, &dsvd, &dsv);
    }
    if (!dsv) { ID3D11Texture2D_Release(tex); return NULL; }
    if (w == 640 && h == 576) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        sd.ViewDimension = ms ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (!ms) sd.Texture2D.MipLevels = 1;
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, &sd, &dep_cache[free_i].srv);
    }
    dep_cache[free_i].k = key;
    dep_cache[free_i].addr = addr;
    dep_cache[free_i].last_use = ++surface_clock;
    dep_cache[free_i].tex = tex;
    dep_cache[free_i].dsv = dsv;
    return dsv;
}

static void invalidate_camera(void) {
    end_pass();
    unbind_ps_srvs();
    for(int i=0;i<ntargets;i++) if(targets[i].w==640 && targets[i].h==576) {
        release_target_gpu(&targets[i],0);
        targets[i].scale=targets[i].dirty=0;
    }
    clear_depth_cache();
}

void gpu_clear_depth(uint32_t zeta_addr, uint32_t width, uint32_t height, float depth, uint32_t stencil, int mask) {
    if (!mask || !gpu_ready()) return;
    pthread_mutex_lock(&gpu_lock);
    if(dlss_failed && dlss_mode && motion_frame!=nv2a_frame_count()) {
        invalidate_camera();
        drop_guides();
        dxr_path_mode(paths_enabled,0);
        fprintf(stderr,"[ngx] restored native rendering\n");
    }
    ID3D11DepthStencilView *dsv = depth_target(zeta_addr, width, height, 1);
    if (dsv) {
        UINT fl = ((mask & 1) ? D3D11_CLEAR_DEPTH : 0) | ((mask & 2) ? D3D11_CLEAR_STENCIL : 0);
        ID3D11DeviceContext_ClearDepthStencilView(ctx, dsv, fl, depth, (UINT8)stencil);
        draws_unflushed++;
    }
    pthread_mutex_unlock(&gpu_lock);
}

static int clear_target_color(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t argb, uint32_t surface) {
    if (!gpu_ready() || !width || !height || !pitch) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    Target *tg = ensure_color_target(addr, pitch, width, height, surface);
    if (tg && tg->hi_rtv) {
        end_pass();
        float c[4] = { ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, ((argb >> 24) & 255) / 255.f };
        ID3D11DeviceContext_ClearRenderTargetView(ctx, tg->hi_rtv, c);
        tg->written = 1; tg->dirty = 1; tg->ms_stale = 1;
        mark_face(tg);
        draws_unflushed++;
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}

int gpu_clear_color(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t argb) {
    return clear_target_color(addr, pitch, width, height, argb, 0);
}
static uint32_t c565(uint16_t v);
int gpu_clear_rgb565(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t rgb, uint32_t surface) {
    return clear_target_color(addr, pitch, width, height, c565((uint16_t)rgb), surface);
}

int gpu_clear_color_rect(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height,
                         uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t argb) {
    if (!gpu_ready() || !width || !height || !pitch || x1 < x0 || y1 < y0) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    Target *tg = ensure_color_target(addr, pitch, width, height, 0);
    if (tg && tg->hi_rtv) {
        end_pass();
        unbind_ps_srvs();
        if (x1 >= width) x1 = width - 1;
        if (y1 >= height) y1 = height - 1;
        uint32_t hw = scaled_x(width, width, height), hh = scaled_y(height,width,height);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &tg->hi_rtv, NULL);
        D3D11_VIEWPORT vp = { 0.f, 0.f, (float)hw, (float)hh, 0.f, 1.f };
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        D3D11_RECT sr = { (LONG)scaled_x(x0, width, height), (LONG)scaled_y(y0,width,height), (LONG)scaled_x(x1 + 1, width, height), (LONG)scaled_y(y1+1,width,height) };
        ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sr);
        ID3D11DeviceContext_RSSetState(ctx, util_scissor_rs);
        ID3D11DeviceContext_OMSetBlendState(ctx, opaque_bs, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(ctx, disabled_dss, 0);
        float c[4] = { ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, ((argb >> 24) & 255) / 255.f };
        update_cbuffer(cb_util_fill, c, sizeof c);
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(ctx, util_vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, util_fill_ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb_util_fill);
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        tg->written = 1; tg->dirty = 1; tg->ms_stale = 1;
        mark_face(tg);
        draws_unflushed++;
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}

static void invalidate_guest_range(uint32_t addr, uint32_t bytes, int freed) {
    pthread_mutex_lock(&gpu_lock);
    uint64_t end = (uint64_t)addr + bytes;
    for (int i = 0; i < ntargets; i++) {
        Target *tg = &targets[i];
        uint64_t limit = tg->addr + (uint64_t)tg->pitch * tg->h;
        if (!tg->tex1x || addr >= limit || tg->addr >= end) continue;
        mark_face(tg);
        tg->dirty = 0;
        tg->stale = 1;
        if (freed && addr <= tg->addr && limit <= end) {
            bound.valid = 0;
            release_target_gpu(tg, 0);
            memset(tg, 0, sizeof *tg);
        }
    }
    if (freed) {
        while (ntargets && !targets[ntargets - 1].tex1x) --ntargets;
        for (int i = 0; i < DEP_CACHE_SZ; i++) {
            if (dep_cache[i].tex && dep_cache[i].addr >= addr && dep_cache[i].addr < end) {
                bound.valid = 0;
                release_depth(i);
            }
        }
    }
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_cpu_wrote(uint32_t addr, uint32_t bytes) { invalidate_guest_range(addr, bytes, 0); }
void gpu_guest_freed(uint32_t addr, uint32_t bytes) { invalidate_guest_range(addr, bytes, 1); }

void gpu_set_msaa(int n) {
    if (!gpu_ready()) return;
    int c = n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
    if (c >= 8 && !supports_msaa(8)) c = 4;
    if (c >= 4 && !supports_msaa(4)) c = 2;
    if (c >= 2 && !supports_msaa(2)) c = 1;
    pthread_mutex_lock(&gpu_lock);
    if (c != gmsaa && supports_msaa(c)) {
        wait_gpu(1);
        gmsaa = c;
        for (int i = 0; i < ntargets; i++) {
            if (targets[i].ms_rtv) { ID3D11RenderTargetView_Release(targets[i].ms_rtv); targets[i].ms_rtv = NULL; }
            if (targets[i].ms)     { ID3D11Texture2D_Release(targets[i].ms); targets[i].ms = NULL; }
            targets[i].ms_stale = 1;
        }
        clear_depth_cache();
    }
    pthread_mutex_unlock(&gpu_lock);
}
int gpu_msaa_samples(void) { return gmsaa; }
const char *gpu_dlss_status(void) {
    if(!requested_dlss) return use_dxr && paths_enabled && display_filters_enabled() ? " | Hybrid PT" : "";
    if(dlss_failed || !dlss_mode) return " | DLSS unavailable";
    if(!display_filters_enabled() || !nv2a_racing()) return "";
    if(requested_dlss==3 && dlss_mode==2) return paths_enabled ? " | DLSS Perf + RR + hybrid PT" : " | DLSS Perf + RR";
    if(dlss_mode==2) return paths_enabled ? " | DLSS Quality + RR + hybrid PT" : " | DLSS Quality + RR";
    if(requested_dlss==3) return use_dxr && paths_enabled ? " | DLSS Perf + hybrid PT" : " | DLSS Perf";
    return use_dxr && paths_enabled ? " | DLSS Quality + hybrid PT" : " | DLSS Quality";
}
int gpu_toggle_dxr(void) {
    pthread_mutex_lock(&gpu_lock);
    int requested=!use_dxr;
    use_dxr=requested && dev && race_cb && race_ps[0] && race_ps[1] && dxr_start(dev,ctx);
    if(dlss_mode && requested_dlss>=2) {
        wait_gpu(1);
        configure_ng();
        if(!dlss_mode) invalidate_camera();
        bound.valid=0;
    }
    dxr_path_mode(paths_enabled,dlss_mode==2);
    int state = requested && !use_dxr ? -1 : use_dxr;
    pthread_mutex_unlock(&gpu_lock);
    return state;
}
void gpu_set_aniso(int preset) {
    if (!gpu_ready()) return;
    int a = aniso_from_preset(preset);
    pthread_mutex_lock(&gpu_lock);
    if (a != ganiso) {
        wait_gpu(1);
        ganiso = a;
        bound.valid = 0;
        ID3D11SamplerState *null_smps[5] = { NULL, NULL, NULL, NULL, NULL };
        ID3D11DeviceContext_PSSetSamplers(ctx, 0, 5, null_smps);
        for (int i = 0; i < ST_CACHE_SZ; i++) {
            if (ss_cache[i].ss) ID3D11SamplerState_Release(ss_cache[i].ss);
            ss_cache[i].k = 0;
            ss_cache[i].ss = NULL;
        }
    }
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_set_bloomhq(int on) { q_bloomhq = on; }
int gpu_res(void) { for (int i = 0; i < 5; i++) if (res_quarters[i] == gscale) return i; return 2; }

void gpu_set_res(int idx) {
    if (idx < 0 || idx > 4 || !gpu_ready()) return;
    int s = res_quarters[idx];
    pthread_mutex_lock(&gpu_lock);
    if (s != gscale) {
        wait_gpu(1);
        for (int i = 0; i < ntargets; i++) {
            release_target_gpu(&targets[i], 0);
            targets[i].scale = 0;
            targets[i].dirty = 0;
        }
        clear_depth_cache();
        gscale = s;
        configure_ng();
        dxr_path_mode(paths_enabled,dlss_mode==2);
        bound.valid=0;
    }
    pthread_mutex_unlock(&gpu_lock);
}

void *gpu_scanout_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t *tw, uint32_t *th) {
    void *r = NULL;
    pthread_mutex_lock(&gpu_lock);
    Target *tg = find_target(addr);
    if (tg && tg->hi_srv && tg->scale == gscale && tg->w == w && tg->h == h && !tg->stale) {
        end_pass();
        /* The guest can free this surface between scanout and present. */
        ID3D11ShaderResourceView_AddRef(tg->hi_srv);
        r = (void *)tg->hi_srv;
        *tw = scaled_x(w, w, h); *th = scaled_y(h,w,h);
    }
    pthread_mutex_unlock(&gpu_lock);
    return r;
}

void *gpu_read_hi(uint32_t addr, uint32_t *tw, uint32_t *th) {
    void *out = NULL;
    pthread_mutex_lock(&gpu_lock);
    Target *tg = find_target(addr);
    if (tg && tg->hi) {
        wait_gpu_ex(1, 0);
        uint32_t w = scaled_x(tg->w, tg->w, tg->h), h = scaled_y(tg->h,tg->w,tg->h);
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *stg = NULL;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg))) {
            ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)tg->hi);
            D3D11_MAPPED_SUBRESOURCE ms;
            if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &ms))) {
                out = malloc((size_t)w * h * 4);
                if (out) {
                    for (uint32_t y = 0; y < h; y++)
                        memcpy((uint8_t *)out + (size_t)y * w * 4, (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, (size_t)w * 4);
                }
                ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
                *tw = w; *th = h;
            }
            ID3D11Texture2D_Release(stg);
        }
    }
    pthread_mutex_unlock(&gpu_lock);
    return out;
}

/* ---- textures ---- */
static uint32_t deposit(uint32_t v, uint32_t mask) {
    uint32_t r = 0;
    for (uint32_t bit = 1; mask; mask &= mask - 1, bit <<= 1) if (v & bit) r |= mask & -mask;
    return r;
}
static void swizzle_masks(uint32_t w, uint32_t h, uint32_t *mx, uint32_t *my) {
    uint32_t x = 0, y = 0, bit = 1, mb = 1;
    int done;
    do {
        done = 1;
        if (bit < w) { x |= mb; mb <<= 1; done = 0; }
        if (bit < h) { y |= mb; mb <<= 1; done = 0; }
        bit <<= 1;
    } while (!done);
    *mx = x; *my = y;
}
static uint32_t pack(uint32_t a, uint32_t r, uint32_t g, uint32_t b) { return a << 24 | r << 16 | g << 8 | b; }
static uint32_t c565(uint16_t v) { return pack(255, ((v >> 11) & 31) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31); }

static void dxt_color_block(const uint8_t *b, uint32_t out[16], int dxt1) {
    uint16_t c0 = b[0] | (uint16_t)(b[1] << 8), c1 = b[2] | (uint16_t)(b[3] << 8);
    uint32_t p[4], a = c565(c0), c = c565(c1);
    p[0] = a; p[1] = c;
    int r0 = (a >> 16) & 255, g0 = (a >> 8) & 255, b0 = a & 255, r1 = (c >> 16) & 255, g1 = (c >> 8) & 255, b1 = c & 255;
    if (!dxt1 || c0 > c1) {
        p[2] = pack(255, (2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3);
        p[3] = pack(255, (r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3);
    } else { p[2] = pack(255, (r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2); p[3] = 0; }
    uint32_t bits = b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
    for (int i = 0; i < 16; i++) out[i] = p[(bits >> (2 * i)) & 3];
}

static int tex_bpp(uint32_t col) {
    switch (col) {
    case 0x06: case 0x07: case 0x12: case 0x1E: case 0x3A: case 0x3B: case 0x3C: case 0x3F: case 0x40: case 0x41: return 4;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1C: case 0x1D: case 0x1A: case 0x20: case 0x17: case 0x28: case 0x29: return 2;
    case 0x00: case 0x01: case 0x13: case 0x19: case 0x1B: case 0x1F: return 1;
    default: return 0;
    }
}
static size_t level_bytes(uint32_t col, uint32_t w, uint32_t h) {
    if (col == 0x0C || col == 0x0E || col == 0x0F) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * (col == 0x0C ? 8 : 16);
    return (size_t)w * h * tex_bpp(col);
}

static uint32_t *decode_level(const GpuTex *t, uint32_t addr, uint32_t w, uint32_t h) {
    uint32_t col = t->format;
    if (!w || !h || w > 4096 || h > 4096) return NULL;
    uint32_t *out = (uint32_t *)malloc((size_t)w * h * 4);
    if (!out) return NULL;
    const uint8_t *src = G + addr;
    int dxt = col == 0x0C || col == 0x0E || col == 0x0F;
    if (dxt) {
        uint32_t bs = col == 0x0C ? 8 : 16;
        for (uint32_t by = 0; by < (h + 3) / 4; by++)
            for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                const uint8_t *b = src + (size_t)(by * ((w + 3) / 4) + bx) * bs;
                uint32_t px[16];
                dxt_color_block(b + (bs == 16 ? 8 : 0), px, col == 0x0C);
                for (int i = 0; i < 16; i++) {
                    uint32_t a = 255;
                    if (col == 0x0E) { uint8_t n = (b[i / 2] >> ((i & 1) * 4)) & 15; a = n * 17; }
                    else if (col == 0x0F) {
                        uint8_t a0 = b[0], a1 = b[1], al[8];
                        al[0] = a0; al[1] = a1;
                        if (a0 > a1) for (int k = 1; k < 7; k++) al[k + 1] = ((7 - k) * a0 + k * a1) / 7;
                        else { for (int k = 1; k < 5; k++) al[k + 1] = ((5 - k) * a0 + k * a1) / 5; al[6] = 0; al[7] = 255; }
                        uint64_t bits = 0;
                        for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
                        a = al[(bits >> (3 * i)) & 7];
                    }
                    uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h) out[y * w + x] = (px[i] & 0x00FFFFFFu) | (col == 0x0C ? (px[i] & 0xFF000000u) : a << 24);
                }
            }
        return out;
    }
    int bpp = tex_bpp(col);
    if (!bpp) {
        static uint32_t seen;
        if (!(seen & (1u << (col & 31)))) { seen |= 1u << (col & 31); fprintf(stderr, "stw: texture format %#x not decoded yet\n", col); }
        free(out);
        return NULL;
    }
    uint32_t mx = 0, my = 0;
    if (t->swizzled) swizzle_masks(w, h, &mx, &my);
    uint32_t pitch = t->pitch ? t->pitch : w * bpp;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = t->swizzled ? src + (size_t)(deposit(x, mx) + deposit(y, my)) * bpp : src + (size_t)y * pitch + (size_t)x * bpp;
            uint32_t v = 0;
            switch (col) {
            case 0x06: case 0x12: memcpy(&v, p, 4); break;
            case 0x07: case 0x1E: memcpy(&v, p, 4); v |= 0xFF000000u; break;
            case 0x3A: case 0x3F: v = pack(p[3], p[0], p[1], p[2]); break;
            case 0x3B: case 0x40: v = pack(p[0], p[1], p[2], p[3]); break;
            case 0x3C: case 0x41: v = pack(p[0], p[3], p[2], p[1]); break;
            case 0x05: case 0x11: { uint16_t s; memcpy(&s, p, 2); v = c565(s); } break;
            case 0x02: case 0x10: { uint16_t s; memcpy(&s, p, 2); v = pack((s >> 15) * 255, ((s >> 10) & 31) * 255 / 31, ((s >> 5) & 31) * 255 / 31, (s & 31) * 255 / 31); } break;
            case 0x03: case 0x1C: { uint16_t s; memcpy(&s, p, 2); v = pack(255, ((s >> 10) & 31) * 255 / 31, ((s >> 5) & 31) * 255 / 31, (s & 31) * 255 / 31); } break;
            case 0x04: case 0x1D: { uint16_t s; memcpy(&s, p, 2); v = pack(((s >> 12) & 15) * 17, ((s >> 8) & 15) * 17, ((s >> 4) & 15) * 17, (s & 15) * 17); } break;
            case 0x00: case 0x13: v = pack(255, p[0], p[0], p[0]); break;
            case 0x19: case 0x1F: v = pack(p[0], 255, 255, 255); break;
            case 0x01: case 0x1B: v = pack(p[0], p[0], p[0], p[0]); break;
            case 0x1A: case 0x20: v = pack(p[1], p[0], p[0], p[0]); break;
            case 0x17: case 0x28: v = pack(p[1], p[0], p[1], p[0]); break;
            case 0x29: v = pack(p[1], p[1], p[0], p[0]); break;
            }
            out[y * w + x] = v;
        }
    return out;
}

static size_t tex_src_bytes(const GpuTex *t, uint32_t nlev) {
    uint32_t w = t->width, h = t->height;
    int dxt = t->format == 0x0C || t->format == 0x0E || t->format == 0x0F;
    size_t bytes = 0;
    if (!t->swizzled && !dxt) bytes = t->pitch ? (size_t)t->pitch * h : level_bytes(t->format, w, h);
    else for (uint32_t l = 0, lw = w, lh = h; l < nlev; l++, lw = lw > 1 ? lw >> 1 : 1, lh = lh > 1 ? lh >> 1 : 1) bytes += level_bytes(t->format, lw, lh);
    if (!bytes) bytes = (size_t)w * h * 4;
    return bytes > (1u << 24) ? (1u << 24) : bytes;
}

static Target *cur_draw_tg;
static int tex_was_alias;
static uint32_t tex_alias_swz;

static ID3D11ShaderResourceView *snapshot_camera(Target *tg) {
    /* Racing effects sample the current framebuffer repeatedly. D3D11
     * forbids binding it as both input and output, so snapshot on GPU. */
    if (!tg->snapshot) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(tg->hi, &desc);
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &desc, NULL, &tg->snapshot))) return NULL;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tg->snapshot, NULL, &tg->snapshot_srv))) {
            ID3D11Texture2D_Release(tg->snapshot);
            tg->snapshot = NULL;
            return NULL;
        }
    }
    end_pass();
    unbind_ps_srvs();
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)tg->snapshot, (ID3D11Resource *)tg->hi);
    return tg->snapshot_srv;
}

/* PAL cars use paired RGB565 environment maps, rendered one square face
 * at a time (+X,-X,+Y,-Y,+Z,-Z). Sampling the first face as a 2D image
 * repeats pieces of the scenery across windows and curved panels. */
typedef struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *view;
    uint32_t addr, width, size, frame;
    uint64_t revision[6], epoch, age;
} CarCube;

static ID3D11ShaderResourceView *car_cube(const GpuTex *t) {
    static CarCube cache[12];
    static uint64_t clock;
    unsigned w=t->width, size=SCL(w);
    if (!t->cube || t->format!=5 || t->height!=w || (w!=64 && w!=128) || t->mip_levels>1)
        return NULL;
    CarCube *c=cache;
    for (unsigned i=0;i<ARRAYSIZE(cache);i++) {
        if (cache[i].tex && cache[i].addr==t->addr && cache[i].width==w && cache[i].size==size) {
            c=&cache[i];
            break;
        }
        if (cache[i].age<c->age) c=&cache[i];
    }
    if (!c->tex || c->addr!=t->addr || c->width!=w || c->size!=size) {
        if (c->view) ID3D11ShaderResourceView_Release(c->view);
        if (c->tex) ID3D11Texture2D_Release(c->tex);
        memset(c,0,sizeof *c);
        D3D11_TEXTURE2D_DESC desc={0};
        desc.Width=desc.Height=size;
        desc.ArraySize=6;
        desc.MipLevels=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags=D3D11_RESOURCE_MISC_TEXTURECUBE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev,&desc,NULL,&c->tex))) return NULL;
        D3D11_SHADER_RESOURCE_VIEW_DESC view={0};
        view.Format=desc.Format;
        view.ViewDimension=D3D11_SRV_DIMENSION_TEXTURECUBE;
        view.TextureCube.MipLevels=1;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource*)c->tex,&view,&c->view))) {
            ID3D11Texture2D_Release(c->tex);
            c->tex=NULL;
            return NULL;
        }
        c->addr=t->addr; c->width=w; c->size=size;
    }
    unsigned frame=nv2a_frame_count();
    if (c->age && c->epoch==face_epoch && c->frame==frame) { c->age=++clock; return c->view; }
    int copying=0;
    for (unsigned i=0;i<6;i++) {
        unsigned addr=t->addr+i*w*w*2;
        Target *face=find_target(addr);
        int gpu=face && face->hi && face->w==w && face->h==w && face->scale==gscale &&
                (face->guest_format&15)==3 && !face->stale;
        if (gpu && c->revision[i] && c->revision[i]==face->face_revision) continue;
        if (!copying) {
            unbind_ps_srvs();
            ID3D11DeviceContext_OMSetRenderTargets(ctx,0,NULL,NULL);
            copying=1;
        }
        if (gpu) {
            ID3D11DeviceContext_CopySubresourceRegion(ctx,(ID3D11Resource*)c->tex,i,0,0,0,
                                                     (ID3D11Resource*)face->hi,0,NULL);
            c->revision[i]=face->face_revision;
        } else {
            /* A face may only exist in guest memory after a scene change. */
            uint32_t *pixels=decode_level(t,addr,w,w);
            if (!pixels) return NULL;
            if (size!=w) {
                uint32_t *large=malloc(size*size*4);
                if (!large) { free(pixels); return NULL; }
                for (unsigned y=0;y<size;y++) for (unsigned x=0;x<size;x++)
                    large[y*size+x]=pixels[(y*w/size)*w+x*w/size];
                free(pixels);
                pixels=large;
            }
            ID3D11DeviceContext_UpdateSubresource(ctx,(ID3D11Resource*)c->tex,i,NULL,pixels,size*4,0);
            free(pixels);
            c->revision[i]=0;
        }
    }
    c->epoch=face_epoch; c->frame=frame; c->age=++clock;
    return c->view;
}

static ID3D11ShaderResourceView *target_texture(const GpuTex *t, int *needs_end_pass) {
    int linear32 = t->format == 0x12 || t->format == 0x1E || t->format == 0x41;
    Target *tg = find_target(t->addr);
    if (!tg || !tg->hi_srv || tg->w != t->width || tg->h != t->height || tg->scale != gscale) return NULL;
    int rgb565 = (tg->guest_format == 0x203 && t->format == 5) ||
                 (tg->guest_format == 3 && t->format == 0x11 && tg->pitch == t->pitch);
    if (!rgb565 && (!linear32 || tg->guest_format || tg->pitch != t->pitch)) return NULL;
    if (active_ms_target == tg) *needs_end_pass = 1;
    if (tg->stale) { upload_1x_from_ram(tg); tg->stale = 0; tg->ms_stale = 1; }
    tex_alias_swz = (t->format == 0x1E) ? 1u : (t->format == 0x41) ? 2u : 0u;
    if (tg == cur_draw_tg) return snapshot_camera(tg);
    return tg->hi_srv;
}

static ID3D11ShaderResourceView *get_texture(const GpuTex *t, int *needs_end_pass, const uint32_t **tile) {
    tex_was_alias = 0;
    tex_alias_swz = 0;
    if (!t->enabled) return white_srv;
    ID3D11ShaderResourceView *alias = target_texture(t, needs_end_pass);
    if (alias) { tex_was_alias = 1; return alias; }

    uint32_t w = t->width, h = t->height;
    uint32_t nlev = 1;
    if ((t->swizzled || t->format == 0x0C || t->format == 0x0E || t->format == 0x0F) && t->mip_levels > 1 && !t->cube) {
        uint32_t maxl = 1, m = w > h ? w : h;
        while (m > 1) { m >>= 1; maxl++; }
        nlev = t->mip_levels < maxl ? t->mip_levels : maxl;
    }
    /* Compressed textures are often packed immediately before a render
     * target. Use their actual footprint to avoid a spurious GPU readback. */
    size_t bytes = tex_src_bytes(t, nlev);
    for (int i = 0; i < ntargets; i++) {
        if (targets[i].dirty &&
            t->addr < targets[i].addr + targets[i].pitch * targets[i].h &&
            targets[i].addr < t->addr + bytes) {
            /* Map on the staging texture already waits for its copy. Flushing
             * all targets here also downloads unrelated framebuffers. */
            Target *src = &targets[i];
            static unsigned logs;
            if (logs < 150 && getenv("STW_TEXTRACE")) {
                fprintf(stderr, "[readback] %x %ux%u/%u fmt %x from %x %ux%u/%u self=%d\n",
                        t->addr, w, h, t->pitch, t->format, src->addr, src->w, src->h, src->pitch, src == cur_draw_tg);
                logs++;
            }
            struct timespec a, b;
            clock_gettime(CLOCK_MONOTONIC, &a);
            resolve_target(src);
            clock_gettime(CLOCK_MONOTONIC, &b);
            gpu_wait_n[2]++;
            gpu_wait_ns[2] += (b.tv_sec - a.tv_sec) * 1000000000ll + b.tv_nsec - a.tv_nsec;
        }
    }
    /* The game binds the same compressed track textures hundreds of times
     * per frame. Linear images and render targets can change during a frame. */
    int dxt = t->format == 0x0c || t->format == 0x0e || t->format == 0x0f;
    uint32_t frame = nv2a_frame_count();
    uint64_t key = h64w(h64w(h64w(h64w(4, t->addr), t->format), ((uint64_t)w << 16) | h), dxt ? nlev : t->pitch);
    uint64_t hash = 0;

    int slot = -1, oldest = 0;
    uint32_t oldest_age = UINT32_MAX;
    /* Aligned addresses with the same format and dimensions otherwise
     * compete for the same 16 slots even when most of the cache is free. */
    uint32_t mix = (uint32_t)(key ^ (key >> 32));
    mix ^= mix >> 16;
    mix *= 0x7feb352du;
    mix ^= mix >> 15;
    uint32_t start = mix % TEX_CACHE_SZ;
    for (int n = 0; n < 16; n++) {
        uint32_t idx = (start + n) % TEX_CACHE_SZ;
        if (tex_cache[idx].tex && tex_cache[idx].k == key) {
            if ((dxt && tex_cache[idx].frame == frame) ||
                tex_cache[idx].hash == (hash = hash_mem(G + t->addr, bytes))) {
                tex_cache[idx].age = ++tex_clock;
                tex_cache[idx].frame = frame;
                if (tile) *tile=tex_cache[idx].tile;
                return tex_cache[idx].srv;
            }
            slot = (int)idx;
            break;
        }
        if (!tex_cache[idx].tex && slot < 0) slot = (int)idx;
        if (tex_cache[idx].age < oldest_age) { oldest_age = tex_cache[idx].age; oldest = (int)idx; }
    }
    if (slot < 0) slot = oldest;

    if (!hash) hash = hash_mem(G + t->addr, bytes);
    uint32_t *px0 = decode_level(t, t->addr, w, h);
    if (!px0) return white_srv;

    D3D11_SUBRESOURCE_DATA sds[16];
    uint32_t *allocs[16] = {0};
    allocs[0] = px0;
    sds[0].pSysMem = px0; sds[0].SysMemPitch = w * 4; sds[0].SysMemSlicePitch = 0;
    uint32_t lw = w, lh = h, addr = t->addr + (uint32_t)level_bytes(t->format, w, h);
    uint32_t actual_lev = 1;
    for (uint32_t l = 1; l < nlev && l < 16; l++) {
        lw = lw > 1 ? lw >> 1 : 1; lh = lh > 1 ? lh >> 1 : 1;
        uint32_t *lp = decode_level(t, addr, lw, lh);
        if (!lp) break;
        allocs[l] = lp;
        sds[l].pSysMem = lp; sds[l].SysMemPitch = lw * 4; sds[l].SysMemSlicePitch = 0;
        actual_lev++;
        addr += (uint32_t)level_bytes(t->format, lw, lh);
    }

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = actual_lev; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tex = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &td, sds, &tex);
    // Keep a small diffuse mip even with DXR off so F11 works mid-race.
    if (SUCCEEDED(hr) && tex) {
        unsigned l=0;
        while (l+1<actual_lev && (w>>(l+1))>=DXR_TILE && (h>>(l+1))>=DXR_TILE) l++;
        unsigned tw=w>>l, th=h>>l;
        for (unsigned y=0;y<DXR_TILE;y++) for (unsigned x=0;x<DXR_TILE;x++)
            tex_cache[slot].tile[y*DXR_TILE+x]=allocs[l][((2*y+1)*th/(2*DXR_TILE))*tw+(2*x+1)*tw/(2*DXR_TILE)];
        if (tile) *tile=tex_cache[slot].tile;
    }
    for (uint32_t l = 0; l < actual_lev; l++) free(allocs[l]);
    if (FAILED(hr) || !tex) return white_srv;
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);

    if (tex_cache[slot].srv) ID3D11ShaderResourceView_Release(tex_cache[slot].srv);
    if (tex_cache[slot].tex) ID3D11Texture2D_Release(tex_cache[slot].tex);
    tex_cache[slot].k = key;
    tex_cache[slot].hash = hash;
    tex_cache[slot].frame = frame;
    tex_cache[slot].tex = tex;
    tex_cache[slot].srv = srv;
    tex_cache[slot].age = ++tex_clock;
    return srv;
}

/* ---- pipeline state objects ---- */
static D3D11_TEXTURE_ADDRESS_MODE addr_mode(uint32_t m) {
    switch (m) {
    case 2: return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 3: case 5: return D3D11_TEXTURE_ADDRESS_CLAMP;
    case 4: return D3D11_TEXTURE_ADDRESS_BORDER;
    default: return D3D11_TEXTURE_ADDRESS_WRAP;
    }
}

static ID3D11SamplerState *get_sampler(const GpuTex *t) {
    uint32_t mn = (t->filter >> 16) & 0xFF, mg = (t->filter >> 24) & 0xF, u = t->address & 0xF, v = (t->address >> 8) & 0xF;
    uint32_t mips = (t->swizzled || t->format == 0x0C || t->format == 0x0E || t->format == 0x0F) ? t->mip_levels : 1;
    uint64_t key = ((uint64_t)mn << 48) | ((uint64_t)(mips > 1) << 40) | ((uint64_t)mg << 32) | ((uint64_t)u << 16) | v | 0x8000000000000000ull;
    uint32_t idx = (uint32_t)((key * 2654435761ull) % ST_CACHE_SZ);
    for (int n = 0; n < ST_CACHE_SZ && ss_cache[idx].k; n++, idx = (idx + 1) % ST_CACHE_SZ)
        if (ss_cache[idx].k == key) return ss_cache[idx].ss;

    int min_lin = !(mn == 1 || mn == 3 || mn == 5);
    int mag_lin = (mg != 1);
    int mip_lin = (mips > 1 && (mn == 5 || mn == 6));
    int has_mip = (mips > 1 && mn >= 3 && mn <= 6);

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof sd);
    if (ganiso > 1 && has_mip && min_lin && mag_lin) {
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = ganiso > 16 ? 16 : (UINT)ganiso;
        sd.MipLODBias = (ganiso >= 8) ? -0.25f : 0.0f;
    } else {
        sd.Filter = (D3D11_FILTER)((min_lin ? 0x10 : 0) | (mag_lin ? 0x04 : 0) | (mip_lin ? 0x01 : 0));
    }
    sd.AddressU = addr_mode(u);
    sd.AddressV = addr_mode(v);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = has_mip ? D3D11_FLOAT32_MAX : 0.0f;
    ID3D11SamplerState *s = NULL;
    ID3D11Device_CreateSamplerState(dev, &sd, &s);
    if (!ss_cache[idx].k) { ss_cache[idx].k = key; ss_cache[idx].ss = s; }
    return s;
}

static D3D11_BLEND blend_factor_rgb(uint32_t f) {
    switch (f) {
    case 0: return D3D11_BLEND_ZERO;
    case 1: return D3D11_BLEND_ONE;
    case 0x300: return D3D11_BLEND_SRC_COLOR;
    case 0x301: return D3D11_BLEND_INV_SRC_COLOR;
    case 0x302: return D3D11_BLEND_SRC_ALPHA;
    case 0x303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x304: return D3D11_BLEND_DEST_ALPHA;
    case 0x305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x306: return D3D11_BLEND_DEST_COLOR;
    case 0x307: return D3D11_BLEND_INV_DEST_COLOR;
    case 0x308: return D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default: return D3D11_BLEND_ONE;
    }
}
static D3D11_BLEND blend_factor_alpha(uint32_t f, int is_dest) {
    D3D11_BLEND b = blend_factor_rgb(f);
    switch (b) {
    case D3D11_BLEND_SRC_COLOR:     return D3D11_BLEND_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3D11_BLEND_DEST_COLOR:    return D3D11_BLEND_DEST_ALPHA;
    case D3D11_BLEND_INV_DEST_COLOR:return D3D11_BLEND_INV_DEST_ALPHA;
    case D3D11_BLEND_SRC_ALPHA_SAT: return is_dest ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA_SAT;
    default: return b;
    }
}

static ID3D11BlendState *get_blend_state(const GpuDraw *d) {
    uint64_t key = h64w(h64w(h64w(h64w(h64w(0xB1E4DULL, d->blend_enable), d->blend_src), d->blend_dst), d->blend_eq), d->color_mask) | 1ULL;
    uint32_t idx = (uint32_t)(key % ST_CACHE_SZ);
    for (int n = 0; n < ST_CACHE_SZ && bs_cache[idx].k; n++, idx = (idx + 1) % ST_CACHE_SZ)
        if (bs_cache[idx].k == key) return bs_cache[idx].bs;

    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof bd);
    D3D11_RENDER_TARGET_BLEND_DESC *rt = &bd.RenderTarget[0];
    UINT8 wm = 0;
    if (d->color_mask & (1u << 16)) wm |= D3D11_COLOR_WRITE_ENABLE_RED;
    if (d->color_mask & (1u << 8))  wm |= D3D11_COLOR_WRITE_ENABLE_GREEN;
    if (d->color_mask & 1u)         wm |= D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (d->color_mask & (1u << 24)) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    rt->RenderTargetWriteMask = wm;
    // Opaque motion vectors must not inherit colour blending or alpha masks.
    bd.IndependentBlendEnable = requested_dlss!=0;
    if(bd.IndependentBlendEnable) for(int i=1;i<8;i++) {
        D3D11_RENDER_TARGET_BLEND_DESC *other=&bd.RenderTarget[i];
        other->SrcBlend=other->SrcBlendAlpha=D3D11_BLEND_ONE;
        other->DestBlend=other->DestBlendAlpha=D3D11_BLEND_ZERO;
        other->BlendOp=other->BlendOpAlpha=D3D11_BLEND_OP_ADD;
    }
    bd.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
    if (d->blend_enable) {
        rt->BlendEnable = TRUE;
        rt->SrcBlend = blend_factor_rgb(d->blend_src);
        rt->DestBlend = blend_factor_rgb(d->blend_dst);
        rt->SrcBlendAlpha = blend_factor_alpha(d->blend_src, 0);
        rt->DestBlendAlpha = blend_factor_alpha(d->blend_dst, 1);
        D3D11_BLEND_OP op = D3D11_BLEND_OP_ADD;
        switch (d->blend_eq) {
        case 0x800A: op = D3D11_BLEND_OP_SUBTRACT; break;
        case 0x800B: op = D3D11_BLEND_OP_REV_SUBTRACT; break;
        case 0x8007: op = D3D11_BLEND_OP_MIN; break;
        case 0x8008: op = D3D11_BLEND_OP_MAX; break;
        }
        rt->BlendOp = rt->BlendOpAlpha = op;
    }
    ID3D11BlendState *bs = NULL;
    ID3D11Device_CreateBlendState(dev, &bd, &bs);
    if (!bs_cache[idx].k) { bs_cache[idx].k = key; bs_cache[idx].bs = bs; }
    return bs;
}

static D3D11_COMPARISON_FUNC cmp_func(uint32_t f) {
    switch (f) {
    case 0x200: return D3D11_COMPARISON_NEVER;
    case 0x201: return D3D11_COMPARISON_LESS;
    case 0x202: return D3D11_COMPARISON_EQUAL;
    case 0x203: return D3D11_COMPARISON_LESS_EQUAL;
    case 0x204: return D3D11_COMPARISON_GREATER;
    case 0x205: return D3D11_COMPARISON_NOT_EQUAL;
    case 0x206: return D3D11_COMPARISON_GREATER_EQUAL;
    default:    return D3D11_COMPARISON_ALWAYS;
    }
}
static D3D11_STENCIL_OP stencil_op(uint32_t op) {
    switch (op) {
    case 0x0000: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

static ID3D11DepthStencilState *get_ds_state(const GpuDraw *d) {
    uint64_t dk = h64w(h64w(0xD5ULL, d->depth_enable ? d->depth_func : 0x207), d->depth_enable && d->depth_write);
    if (d->stencil_enable) {
        dk = h64w(h64w(h64w(h64w(dk, d->stencil_func), d->stencil_rmask), d->stencil_wmask), d->stencil_fail);
        dk = h64w(h64w(dk, d->stencil_zfail), d->stencil_zpass);
    }
    dk |= 1ULL;
    uint32_t idx = (uint32_t)(dk % ST_CACHE_SZ);
    for (int n = 0; n < ST_CACHE_SZ && ds_cache[idx].k; n++, idx = (idx + 1) % ST_CACHE_SZ)
        if (ds_cache[idx].k == dk) return ds_cache[idx].ds;

    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof dd);
    dd.DepthEnable = TRUE;
    dd.DepthFunc = d->depth_enable ? cmp_func(d->depth_func) : D3D11_COMPARISON_ALWAYS;
    dd.DepthWriteMask = (d->depth_enable && d->depth_write) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    if (d->stencil_enable) {
        dd.StencilEnable = TRUE;
        dd.StencilReadMask = (UINT8)d->stencil_rmask;
        dd.StencilWriteMask = (UINT8)d->stencil_wmask;
        D3D11_DEPTH_STENCILOP_DESC op = {
            stencil_op(d->stencil_fail),
            stencil_op(d->stencil_zfail),
            stencil_op(d->stencil_zpass),
            cmp_func(d->stencil_func)
        };
        dd.FrontFace = dd.BackFace = op;
    }
    ID3D11DepthStencilState *ds = NULL;
    ID3D11Device_CreateDepthStencilState(dev, &dd, &ds);
    if (!ds_cache[idx].k) { ds_cache[idx].k = dk; ds_cache[idx].ds = ds; }
    return ds;
}

static ID3D11RasterizerState *get_rs_state(const GpuDraw *d, int msaa_active, int noclamp) {
    INT bias = d->poly_off_fill ? (INT)lrintf(d->poly_off_bias) : 0;
    uint32_t slope_bits = 0;
    if (d->poly_off_fill) memcpy(&slope_bits, &d->poly_off_scale, 4);
    uint64_t rk = h64w(h64w(h64w(h64w(h64w(0xA57ULL, d->front_face), d->cull_enable ? d->cull_face : 0),
                                 (uint64_t)(uint32_t)bias), slope_bits), (uint64_t)(msaa_active * 2 + noclamp)) | 1ULL;
    uint32_t idx = (uint32_t)(rk % ST_CACHE_SZ);
    for (int n = 0; n < ST_CACHE_SZ && rs_cache[idx].k; n++, idx = (idx + 1) % ST_CACHE_SZ)
        if (rs_cache[idx].k == rk) return rs_cache[idx].rs;

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = !d->cull_enable ? D3D11_CULL_NONE : (d->cull_face == 0x404 ? D3D11_CULL_FRONT : D3D11_CULL_BACK);
    rd.FrontCounterClockwise = (d->front_face == 0x901) ? TRUE : FALSE;
    rd.DepthBias = bias;
    rd.SlopeScaledDepthBias = d->poly_off_fill ? d->poly_off_scale : 0.0f;
    rd.DepthClipEnable = noclamp ? TRUE : FALSE;   /* FALSE = clamp depth (required for z-fail shadow volumes) */
    rd.ScissorEnable = TRUE;
    rd.MultisampleEnable = msaa_active ? TRUE : FALSE;
    ID3D11RasterizerState *rs = NULL;
    ID3D11Device_CreateRasterizerState(dev, &rd, &rs);
    if (!rs_cache[idx].k) { rs_cache[idx].k = rk; rs_cache[idx].rs = rs; }
    return rs;
}

static ID3D11VertexShader *get_vs(const GpuDraw *d) {
    uint64_t h = 1;
    if (!d->fixed_transform) {
        h = hash_mem((const uint8_t *)d->vsh, 136 * 4 * sizeof(uint32_t));
        h = h64w(h, (uint64_t)d->vsh_start) | 1ULL;
    }
    uint32_t idx = (uint32_t)(h % VS_CACHE_SZ);
    for (int n = 0; n < VS_CACHE_SZ && vs_cache[idx].k; n++, idx = (idx + 1) % VS_CACHE_SZ)
        if (vs_cache[idx].k == h) return vs_cache[idx].vs;

    char *src = vsh_to_hlsl(d->fixed_transform ? NULL : d->vsh, d->vsh_start, 136);
    ID3DBlob *b = NULL;
    ID3D11VertexShader *vs = NULL;
    if (compile_hlsl(src, "vs_main", "vs_5_0", &b)) {
        ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &vs);
        ID3D10Blob_Release(b);
    }
    free(src);
    if (vs && !vs_cache[idx].k) { vs_cache[idx].k = h; vs_cache[idx].vs = vs; }
    return vs;
}

static ID3D11PixelShader *get_ps(const GpuDraw *d) {
    uint64_t h = 1469598103934665603ull;
    h = h64(&d->psh.control, sizeof d->psh.control, h);
    h = h64(d->psh.rgb_icw, sizeof d->psh.rgb_icw, h);
    h = h64(d->psh.rgb_ocw, sizeof d->psh.rgb_ocw, h);
    h = h64(d->psh.alpha_icw, sizeof d->psh.alpha_icw, h);
    h = h64(d->psh.alpha_ocw, sizeof d->psh.alpha_ocw, h);
    h = h64w(h64w(h64w(h, d->psh.final0), d->psh.final1), d->psh.stage_program);
    h = h64w(h64w(h64w(h, d->psh.alpha_test), d->psh.alpha_func), d->psh.other_stage_input) | 1ULL;
    uint32_t idx = (uint32_t)(h % PS_CACHE_SZ);
    for (int n = 0; n < PS_CACHE_SZ && ps_cache[idx].k; n++, idx = (idx + 1) % PS_CACHE_SZ)
        if (ps_cache[idx].k == h) return ps_cache[idx].ps;

    char *src = psh_to_hlsl(&d->psh);
    if (getenv("STW_SHADERLOG") && d->psh.stage_program == strtoul(getenv("STW_SHADERLOG"), NULL, 16))
        fprintf(stderr, "---- pixel shader ----\n%s\n", src);
    ID3DBlob *b = NULL;
    ID3D11PixelShader *ps = NULL;
    if (compile_hlsl(src, "fs_main", "ps_5_0", &b)) {
        ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &ps);
        ID3D10Blob_Release(b);
    }
    free(src);
    if (ps && !ps_cache[idx].k) { ps_cache[idx].k = h; ps_cache[idx].ps = ps; }
    return ps;
}

/* ---- widescreen ---- */
int gpu_widescreen(void) {
    static int w = -1;
    if (w < 0) w = getenv("STW_WIDE") ? atoi(getenv("STW_WIDE")) != 0 : stw_settings_get().widescreen;
    return w;
}

/* All pieces of a widget use the same viewport, including shadows,
 * the moving tach needle, and the track map's 3D markers. */
enum { HUD_NONE, HUD_LEFT, HUD_RANK, HUD_RIGHT, HUD_DIAL, HUD_SIDE_DIAL, HUD_MAP, HUD_CENTER, HUD_MIRROR };
static int race_widget(const GpuDraw *d) {
    if (d->width != 640 || d->height != 480 || !nv2a_racing() || d->nuniq != 4 ||
        d->tex[0].width >= 640) return HUD_NONE;
    // The chase camera leaves vertex attribute 10 disabled.
    uint32_t mask=d->attr_mask & ~0x400u;
    if (d->fixed_transform) return mask == 0x1205 ? HUD_MAP : HUD_NONE;
    if (mask != 0x1219 || d->tex[0].width > 256 || d->verts[0] < 0) return HUD_NONE;
    float x = d->verts[0], y = d->verts[1];
    if (d->tex[0].width == 256 && d->tex[0].height == 64 && y < 50 && x > 180 && x < 200)
        return HUD_MIRROR;
    if (x < 175 && d->tex[0].width <= 128) return y < 240 ? HUD_LEFT : HUD_RANK;
    if (x > 450 && y < 100) return HUD_RIGHT;
    if (x > 360 && y > 220 && d->attr_mask==0x1219) return HUD_SIDE_DIAL;
    if (y > 300 && x > 220 && x < 445) return HUD_DIAL;
    return HUD_CENTER;
}

/* Menu labels and prompts use a different vertex layout from the HUD.
 * The small font atlas is submitted as a batch, not one draw per letter. */
static int ui_sprite(const GpuDraw *d, int widget) {
    if (gscale<=4 || d->fixed_transform || d->width!=640 || d->height!=480 ||
        !d->tex[0].normalized || d->tex[0].cube || d->tex[0].width<4 ||
        d->tex[0].height<4 || d->psh.stage_program!=1) return 0;
    if (widget && widget!=HUD_MIRROR && widget!=HUD_MAP) return 1;
    if (d->attr_mask==0x209 && d->tex[0].format==0x0f) return 1;
    return d->attr_mask==0x219 && d->nuniq==4 &&
           (d->tex[0].format==0x0e || d->tex[0].format==0x0f || d->tex[0].format==6);
}

static void hud_viewport(D3D11_VIEWPORT *vp, int widget) {
    if (!widget || widget == HUD_MIRROR) return;
    static float scale;
    if (!scale) {
        const char *opt = getenv("STW_HUD_SCALE");
        float s = opt ? (float)atof(opt) : 0.78f;
        scale = (s >= 0.6f && s <= 1.f) ? s : 0.78f;
    }
    float x = 0.5f, y = 0.5f, sx = scale;
    if (widget == HUD_LEFT || widget == HUD_RANK || widget == HUD_MAP) x = 0.f;
    if (widget == HUD_RIGHT || widget == HUD_SIDE_DIAL) x = 1.f;
    if (widget == HUD_LEFT || widget == HUD_RIGHT) y = 0.f;
    if (widget == HUD_RANK || widget == HUD_MAP || widget == HUD_DIAL || widget == HUD_SIDE_DIAL) y = 1.f;
    if (gpu_widescreen() && widget != HUD_DIAL && widget != HUD_SIDE_DIAL) sx *= 0.75f;
    vp->TopLeftX = vp->Width * x * (1.f - sx);
    vp->TopLeftY = vp->Height * y * (1.f - scale);
    vp->Width *= sx;
    vp->Height *= scale;
}

/* Recover the focal lengths and projection depth coefficient from the
 * composite matrix, cancelling model rotation and uniform scale. */
static float dot3(const float *a, const float *b) {
    return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
}
static void race_camera(const GpuDraw *d) {
    static uint32_t last;
    uint32_t frame = nv2a_frame_count();
    if (frame == last) return;
    const float *x=d->consts, *y=x+4, *z=x+8, *w=x+12;
    float ww=dot3(w,w);
    if (ww < 1e-8f || d->clip_max <= 0) return;
    float a=dot3(z,w)/ww/d->clip_max, cx=dot3(x,w)/ww, cy=dot3(y,w)/ww;
    float fx=sqrtf(fmaxf(0,dot3(x,x)/ww-cx*cx))/640;
    float fy=sqrtf(fmaxf(0,dot3(y,y)/ww-cy*cy))/576;
    if (!(a>=.99999f && a<1.1f && fx>.15f && fy>.15f)) return;
    lighting.far_z=fmaxf(a,1.f);
    lighting.fx=fx; lighting.fy=-fy;
    last=frame;
}

/* Use the first feedback snapshot for conventional rendering. Temporal
 * rendering needs all late draws before the mirror or HUD takes over. */
enum { BEFORE_HUD, FEEDBACK, BEFORE_MIRROR };
static void light_race(Target *tg, ID3D11DepthStencilView *dsv, ID3D11RenderTargetView *rtv, int ms, int feedback) {
    static uint32_t last;
    uint32_t frame=nv2a_frame_count();
    if (last==frame || !race_cb || !race_ps[ms] || !lighting.fx ||
        (!(lighting.flags & ~RACE_PAINT) && !use_dxr && !dlss_mode)) return;
    ID3D11ShaderResourceView *src[3] = { NULL, NULL, NULL };
    for (int i=0; i<DEP_CACHE_SZ; i++) if (dep_cache[i].dsv==dsv) src[1]=dep_cache[i].srv;
    if (!src[1]) return;
    src[0]=feedback==FEEDBACK ? tg->snapshot_srv : snapshot_camera(tg);
    if (!src[0]) return;
    if (feedback!=FEEDBACK) tg->ms_stale=1;
    last=frame;
    lighting.width=(float)scaled_x(tg->w,tg->w,tg->h);
    if (use_dxr) src[2]=dxr_trace(frame,lighting.fx,lighting.fy,lighting.quality);
    lighting.height=(float)scaled_y(tg->h,tg->w,tg->h);
    if (frame%180==0 && getenv("STW_TEXTRACE"))
        fprintf(stderr, "[lighting] frame %u bits=%u quality=%u focal=%.3f,%.3f far=%.7f MSAA=%d\n",
                frame, lighting.flags, lighting.quality,lighting.fx,lighting.fy,lighting.far_z,ms ? gmsaa : 1);
    unbind_ps_srvs();
    int ng=dlss_mode && !dlss_failed && motion_frame==frame ? dlss_mode : 0;
    ID3D11RenderTargetView *mrt[]={rtv,guide[NGX_COLOR],guide[NGX_DEPTH],guide[NGX_NORMAL],
        guide[NGX_DIFFUSE],guide[NGX_SPECULAR],guide[NGX_DISTANCE]};
    ID3D11DeviceContext_OMSetRenderTargets(ctx,ng==2?7:ng?3:1,mrt,NULL);
    D3D11_VIEWPORT vp = {0,0,lighting.width,lighting.height,0,1};
    ID3D11DeviceContext_RSSetViewports(ctx,1,&vp);
    ID3D11DeviceContext_RSSetState(ctx,util_rs);
    ID3D11DeviceContext_OMSetBlendState(ctx,opaque_bs,NULL,0xffffffffu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx,disabled_dss,0);
    ID3D11DeviceContext_IASetInputLayout(ctx,NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx,util_vs,NULL,0);
    ID3D11DeviceContext_PSSetShader(ctx,race_ps[ms],NULL,0);
    uint32_t saved=lighting.flags;
    if (src[2]) lighting.flags=(saved & ~(RACE_CONTACT|RACE_SSR)) | 32u;
    if(ng) lighting.flags|=ng==2 ? 192 : 64;
    update_cbuffer(race_cb,&lighting,sizeof lighting);
    lighting.flags=saved;
    ID3D11DeviceContext_PSSetConstantBuffers(ctx,0,1,&race_cb);
    ID3D11DeviceContext_PSSetShaderResources(ctx,0,3,src);
    ID3D11DeviceContext_PSSetSamplers(ctx,0,1,&lin_clamp_smp);
    ID3D11DeviceContext_Draw(ctx,3,0);
    unbind_ps_srvs();
    if (src[2]) dxr_consumed();
    if(ng && (ng==1 || src[2])) reconstruct(frame,feedback);
}

static void finish_forward_view(uint32_t color,uint32_t zeta) {
    if(!dlss_mode || motion_frame!=nv2a_frame_count() || evaluated_frame==motion_frame ||
       !display_filters_enabled()) return;
    Target *tg=find_target(color);
    if(!tg || tg->w!=640 || tg->h!=576 || !tg->hi_rtv) return;
    ID3D11DepthStencilView *depth=depth_target(zeta,640,576,0);
    if(depth) light_race(tg,depth,tg->hi_rtv,0,BEFORE_MIRROR);
}
void gpu_before_mirror(uint32_t color,uint32_t zeta) {
    pthread_mutex_lock(&gpu_lock);
    finish_forward_view(color,zeta);
    pthread_mutex_unlock(&gpu_lock);
}

void gpu_draw(const GpuDraw *d_in) {
    PROFILE_BEGIN(render_time);
    if (!gpu_ready() || !d_in->width || !d_in->height || !d_in->color_pitch) return;
    static int nobloom = -1;
    if (nobloom < 0) nobloom = getenv("STW_NOBLOOM") != NULL;
    if (nobloom && !d_in->depth_enable && d_in->blend_enable && d_in->blend_src == 1 && d_in->blend_dst == 1) return;
    if (d_in->cull_enable && d_in->cull_face == 0x408) return;   /* FRONT_AND_BACK */

    static int nodepth = -1, noclamp = -1;
    if (nodepth < 0) nodepth = getenv("STW_NODEPTH") != NULL;
    if (noclamp < 0) noclamp = getenv("STW_NOCLAMP") != NULL;

    GpuDraw dcopy = *d_in;
    if (nodepth) dcopy.depth_enable = 0;
    const GpuDraw *d = &dcopy;

    size_t vbytes = (size_t)d->nuniq * d->vstride * 16;
    size_t ibytes = (size_t)d->nverts * 4;
    if (!vbytes || !ibytes || vbytes > VRING_VERTS_BYTES || ibytes > VRING_IDX_BYTES) return;

    pthread_mutex_lock(&gpu_lock);
    if (nfences) poll_queries_locked(0);

    PROFILE_STEP(render_time, 1);
    ID3D11VertexShader *vs = get_vs(d);
    ID3D11PixelShader  *ps = get_ps(d);
    Target *tg = ensure_color_target(d->color_addr, d->color_pitch, d->width, d->height, d->surface_format);
    ID3D11DepthStencilView *dsv = depth_target(d->zeta_addr, d->width, d->height, 1);
    if (!vs || !ps || !tg || !tg->hi_rtv || !dsv) {
        pthread_mutex_unlock(&gpu_lock);
        return;
    }

    ID3D11ShaderResourceView *srvs[4];
    ID3D11SamplerState *smps[5];
    PshConsts k;
    memset(&k, 0, sizeof k);
    int needs_end_pass = 0;
    PROFILE_STEP(render_time, 2);
    int widget = race_widget(d);
    int ui=ui_sprite(d,widget);
    int race = nv2a_racing() && d->width == 640 && d->height == 576 && display_filters_enabled();
    int opaque = race && d->fixed_transform && d->clip_w == 640 && d->depth_write;
    static uint32_t camera_frame, camera_z, camera_addr, mirror_frame;
    static float mirror_rect[4];
    if(race && dlss_mode && d->fixed_transform && d->clip_w && d->clip_w<640 &&
       d->clip_x && 2*d->clip_y+d->clip_h==172) {
        if(mirror_frame!=nv2a_frame_count()) finish_forward_view(d->color_addr,d->zeta_addr);
        mirror_frame=nv2a_frame_count();
        mirror_rect[0]=d->clip_x/640.f; mirror_rect[1]=d->clip_y/576.f;
        mirror_rect[2]=(d->clip_x+d->clip_w)/640.f; mirror_rect[3]=(d->clip_y+d->clip_h)/576.f;
    }
    int tracking=race && dlss_mode && !dlss_failed && d->fixed_transform && d->clip_w==640;
    if(tracking) start_motion(nv2a_frame_count());
    if (opaque) {
        race_camera(d);
        camera_frame=nv2a_frame_count();
        camera_z=d->zeta_addr;
        camera_addr=d->color_addr;
    }
    cur_draw_tg = tg;
    for (int i = 0; i < 4; i++) {
        int mode = (d->psh.stage_program >> (i * 5)) & 0x1F;
        int use = d->tex[i].enabled && mode != 0 && mode != 4;
        k.tex_size[i][0] = (float)d->tex[i].width;
        k.tex_size[i][1] = (float)d->tex[i].height;
        k.tex_flags[i][0] = d->tex[i].normalized;
        k.tex_flags[i][1] = use;
        const uint32_t *tile=NULL;
        if (mode==3) {
            srvs[i] = use ? car_cube(&d->tex[i]) : NULL;
            k.tex_flags[i][1] = srvs[i]!=NULL;
            tex_was_alias=tex_alias_swz=0;
        } else {
            srvs[i] = use ? get_texture(&d->tex[i], &needs_end_pass, i==0 ? &tile : NULL) : white_srv;
        }
        if (i==0 && opaque && use_dxr)
            dxr_collect(d,nv2a_frame_count(),lighting.fx,lighting.fy,tile);
        k.tex_flags[i][2] = (use && tex_was_alias && q_bloomhq && gscale > 4 && d->width > d->tex[i].width && d->tex[i].width <= 320) ? 1 : 0;
        if (ui && i==0 && use && !tex_was_alias) k.tex_flags[i][2]=2;
        k.tex_flags[i][3] = use ? tex_alias_swz : 0;
        smps[i] = widget && widget != HUD_MAP && i == 0 ? lin_clamp_smp : get_sampler(&d->tex[i]);
    }
    smps[4] = lin_clamp_smp;
    PROFILE_STEP(render_time, 3);
    if (needs_end_pass) end_pass();

    if (d->width==640 && d->height==480 && d->attr_mask==0xffff &&
        d->tex[0].width==640 && d->tex[0].height==576 && d->tex[0].addr==camera_addr &&
        camera_frame==nv2a_frame_count() && display_filters_enabled()) {
        Target *main_view=find_target(camera_addr);
        if (main_view && main_view!=tg && main_view->hi_srv==srvs[0] && main_view->hi_rtv) {
            ID3D11DepthStencilView *depth=depth_target(camera_z,640,576,0);
            if (depth) light_race(main_view,depth,main_view->hi_rtv,ms_on(640,576),BEFORE_HUD);
            if(dlss_mode && !dlss_failed && evaluated_frame==camera_frame && d->psh.stage_program==1) {
                // The mirror is drawn after the forward camera's NGX pass.
                // Composite that scissor from the current, unjittered surface.
                srvs[3]=srvs[0];
                if(mirror_frame==camera_frame) memcpy(k.tex_size[3],mirror_rect,sizeof mirror_rect);
                else memset(k.tex_size[3],0,sizeof mirror_rect);
                srvs[0]=reconstructed;
                k.tex_flags[0][2]=3;
            }
        }
    }

    int use_ms = ms_on(d->width, d->height);
    ID3D11RenderTargetView *rtv = tg->hi_rtv;
    if (use_ms) {
        if (active_ms_target && active_ms_target != tg) end_pass();
        ID3D11RenderTargetView *m = ensure_ms(tg);
        if (m) { rtv = m; active_ms_target = tg; }
        else { use_ms = 0; gmsaa = 1; clear_depth_cache(); dsv = depth_target(d->zeta_addr, d->width, d->height, 1); }
    } else if (active_ms_target) {
        end_pass();
    }

    if (race && !dlss_mode && d->clip_w==640 && d->attr_mask==0x21 && srvs[0] && srvs[0]==tg->snapshot_srv)
        light_race(tg, dsv, rtv, use_ms, FEEDBACK);

    /* Bind render targets BEFORE binding PS SRVs to satisfy D3D11 hazard tracking */
    ID3D11RenderTargetView *velocity=tracking && opaque && d->depth_enable ? guide[NGX_MOTION] : NULL;
    if (!bound.valid || bound.rtv != rtv || bound.dsv != dsv || bound.velocity!=velocity) {
        unbind_ps_srvs();
        ID3D11RenderTargetView *rts[2]={rtv,velocity};
        ID3D11DeviceContext_OMSetRenderTargets(ctx,velocity?2:1,rts,dsv);
        bound.velocity=velocity;
        bound.rtv = rtv;
        bound.dsv = dsv;
    }
    tg->written = 1;
    tg->dirty = 1;
    mark_face(tg);
    if (!use_ms) tg->ms_stale = 1;

    uint32_t hw = scaled_x(d->width, d->width, d->height), hh = scaled_y(d->height,d->width,d->height);
    D3D11_VIEWPORT vp = { 0.f, 0.f, (float)hw, (float)hh, 0.f, 1.f };
    hud_viewport(&vp, widget);
    if (!bound.valid || memcmp(&vp, &bound.viewport, sizeof vp)) {
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        bound.viewport = vp;
    }
    {
        uint32_t cw = d->clip_w ? d->clip_w : d->width, ch = d->clip_h ? d->clip_h : d->height;
        uint32_t sx = d->clip_x, sy = d->clip_y;
        if (sx + cw > d->width) cw = d->width > sx ? d->width - sx : 0;
        if (sy + ch > d->height) ch = d->height > sy ? d->height - sy : 0;
        D3D11_RECT sr = { (LONG)scaled_x(sx, d->width, d->height), (LONG)scaled_y(sy,d->width,d->height),
                          (LONG)scaled_x(sx + cw, d->width, d->height), (LONG)scaled_y(sy+ch,d->width,d->height) };
        if (!bound.valid || memcmp(&sr, &bound.scissor, sizeof sr)) {
            ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sr);
            bound.scissor = sr;
        }
    }

    ID3D11RasterizerState *rs = get_rs_state(d, use_ms, noclamp);
    if (!bound.valid || rs != bound.rs) {
        ID3D11DeviceContext_RSSetState(ctx, rs);
        bound.rs = rs;
    }
    ID3D11DepthStencilState *ds = get_ds_state(d);
    if (!bound.valid || ds != bound.ds || d->stencil_ref != bound.stencil) {
        ID3D11DeviceContext_OMSetDepthStencilState(ctx, ds, d->stencil_ref);
        bound.ds = ds;
        bound.stencil = d->stencil_ref;
    }
    {
        float bf[4] = { 1.f, 1.f, 1.f, 1.f };
        if (d->blend_enable) {
            float a = ((d->blend_color >> 24) & 255) / 255.f;
            float r = ((d->blend_color >> 16) & 255) / 255.f;
            float g = ((d->blend_color >> 8)  & 255) / 255.f;
            float b = (d->blend_color & 255) / 255.f;
            if (d->blend_src == 0x8003 || d->blend_src == 0x8004 || d->blend_dst == 0x8003 || d->blend_dst == 0x8004)
                bf[0] = bf[1] = bf[2] = bf[3] = a;
            else { bf[0] = r; bf[1] = g; bf[2] = b; bf[3] = a; }
        }
        ID3D11BlendState *blend = get_blend_state(d);
        if (!bound.valid || blend != bound.blend || memcmp(bf, bound.factor, sizeof bf)) {
            ID3D11DeviceContext_OMSetBlendState(ctx, blend, bf, 0xFFFFFFFFu);
            bound.blend = blend;
            memcpy(bound.factor, bf, sizeof bf);
        }
    }

    /* Upload vertices */
    PROFILE_STEP(render_time, 4);
    uint32_t vbase_elem = 0;
    if (can_no_overwrite_srv) {
        size_t aligned = (vbytes + 15u) & ~(size_t)15u;
        D3D11_MAP mtype = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (vbuf_off + aligned > VRING_VERTS_BYTES) { vbuf_off = 0; mtype = D3D11_MAP_WRITE_DISCARD; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf_ring, 0, mtype, 0, &ms))) {
            pthread_mutex_unlock(&gpu_lock);
            return;
        }
        memcpy((uint8_t *)ms.pData + vbuf_off, d->verts, vbytes);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf_ring, 0);
        vbase_elem = (uint32_t)(vbuf_off / 16);
        vbuf_off += aligned;
    } else {
        if (vbytes > (4u << 20)) { pthread_mutex_unlock(&gpu_lock); return; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf_ring, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            pthread_mutex_unlock(&gpu_lock);
            return;
        }
        memcpy(ms.pData, d->verts, vbytes);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf_ring, 0);
        vbase_elem = 0;
    }

    /* Upload indices */
    uint32_t start_index = 0;
    {
        size_t aligned = (ibytes + 15u) & ~(size_t)15u;
        D3D11_MAP mtype = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (ibuf_off + aligned > VRING_IDX_BYTES) { ibuf_off = 0; mtype = D3D11_MAP_WRITE_DISCARD; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)ibuf_ring, 0, mtype, 0, &ms))) {
            pthread_mutex_unlock(&gpu_lock);
            return;
        }
        memcpy((uint8_t *)ms.pData + ibuf_off, d->indices, ibytes);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)ibuf_ring, 0);
        start_index = (uint32_t)(ibuf_off / 4);
        ibuf_off += aligned;
    }

    /* Constant buffers */
    PROFILE_STEP(render_time, 5);
    uint32_t aamode = (d->surface_format >> 12) & 0xF;
    float surf[8] = { (float)d->width, (float)d->height, d->clip_min, d->clip_max,
                      aamode >= 1 ? 2.f : 1.f, aamode >= 2 ? 2.f : 1.f, 1.f, 0.f };
    /* Reflective vehicle passes use camera-space normals and generated
     * reflection coordinates. Exclude ordinary track and HUD textures. */
    if (opaque && (lighting.flags & RACE_PAINT) && d->depth_enable && !d->psh.alpha_test &&
        reflective_panel(d))
        surf[7] = use_dxr ? 1.15f : .65f;
    /* XC_VIDEO_FLAGS already selects the game's 16:9 projection. Its
     * 640x576 focal ratio of 5:8 is correct at 1920x1080. */
    struct { uint32_t mask, stride, base, pad1; float cur[16][4],rows[12],jitter[4]; } vk = { d->attr_mask, d->vstride, vbase_elem, 0 };
    memcpy(vk.cur, d->cur, sizeof vk.cur);
    if(tracking) track_draw(d,vk.rows,vk.jitter,hw,hh);
    static float prev_consts[192 * 4], prev_surf[8];
    static int uploaded;
    int new_vs=!uploaded || memcmp(prev_consts, d->consts, sizeof prev_consts);
    int new_surf=!uploaded || memcmp(prev_surf, surf, sizeof surf);
    if (new_vs) {
        memcpy(prev_consts, d->consts, sizeof prev_consts);
        if (!cb_ring) update_cbuffer(cb_vs_consts, prev_consts, sizeof prev_consts);
    }
    if (new_surf) {
        memcpy(prev_surf, surf, sizeof surf);
        if (!cb_ring) update_cbuffer(cb_vs_surf, surf, sizeof surf);
    }
    uploaded = 1;
    if (!cb_ring) update_cbuffer(cb_vs_vk, &vk, sizeof vk);

    for (int i = 0; i < 9; i++) {
        uint32_t w0 = i < 8 ? d->psh.factor0[i] : d->psh.final_factor0;
        uint32_t w1 = i < 8 ? d->psh.factor1[i] : d->psh.final_factor1;
        k.c0[i][0] = ((w0 >> 16) & 255) / 255.f; k.c0[i][1] = ((w0 >> 8) & 255) / 255.f; k.c0[i][2] = (w0 & 255) / 255.f; k.c0[i][3] = ((w0 >> 24) & 255) / 255.f;
        k.c1[i][0] = ((w1 >> 16) & 255) / 255.f; k.c1[i][1] = ((w1 >> 8) & 255) / 255.f; k.c1[i][2] = (w1 & 255) / 255.f; k.c1[i][3] = ((w1 >> 24) & 255) / 255.f;
    }
    {
        uint32_t f = d->psh.fog_color;
        k.fog[0] = (f & 255) / 255.f; k.fog[1] = ((f >> 8) & 255) / 255.f; k.fog[2] = ((f >> 16) & 255) / 255.f; k.fog[3] = ((f >> 24) & 255) / 255.f;
    }
    k.alpha_ref = d->psh.alpha_ref;
    for (int i = 0; i < 4; i++) {
        const uint32_t *w = d->psh.bump_mat[i];
        uint32_t m[4] = { w[0], w[1], w[3], w[2] };
        memcpy(k.bump_mat[i], m, 16);
        memcpy(&k.bump_scale[i][0], &d->psh.bump_scale[i], 4);
        memcpy(&k.bump_offset[i][0], &d->psh.bump_offset[i], 4);
    }
    static PshConsts prev_k;
    static int have_k;
    int new_ps=!have_k || memcmp(&prev_k, &k, sizeof k);
    if (new_ps) {
        prev_k = k;
        if (!cb_ring) update_cbuffer(cb_ps_consts, &k, sizeof k);
        have_k = 1;
    }
    if (cb_ring && !stream_constants(prev_consts,surf,&vk,&k,new_vs,new_surf,new_ps)) {
        uploaded=have_k=0;
        pthread_mutex_unlock(&gpu_lock);
        return;
    }

    /* Bind & draw */
    PROFILE_STEP(render_time, 6);
    if (!bound.valid) {
        ID3D11Buffer *vs_cbs[3] = { cb_vs_consts, cb_vs_surf, cb_vs_vk };
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_IASetIndexBuffer(ctx, ibuf_ring, DXGI_FORMAT_R32_UINT, 0);
        ID3D11DeviceContext_VSSetShaderResources(ctx, 0, 1, &vbuf_srv);
        if (!cb_ring) {
            ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 3, vs_cbs);
            ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb_ps_consts);
        }
    }
    D3D11_PRIMITIVE_TOPOLOGY topology = d->point_list ? D3D11_PRIMITIVE_TOPOLOGY_POINTLIST : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (!bound.valid || bound.topology != topology) ID3D11DeviceContext_IASetPrimitiveTopology(ctx, topology);
    if (!bound.valid || bound.vs != vs) ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    if (!bound.valid || bound.ps != ps) ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    if (!bound.valid || memcmp(bound.srvs, srvs, sizeof srvs)) {
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 4, srvs);
        memcpy(bound.srvs, srvs, sizeof srvs);
    }
    if (!bound.valid || memcmp(bound.smps, smps, sizeof smps)) {
        ID3D11DeviceContext_PSSetSamplers(ctx, 0, 5, smps);
        memcpy(bound.smps, smps, sizeof smps);
    }
    bound.topology = topology;
    bound.vs = vs;
    bound.ps = ps;
    bound.valid = 1;
    ID3D11DeviceContext_DrawIndexed(ctx, d->nverts, start_index, 0);

    PROFILE_STEP(render_time, 7);
    if (++draws_unflushed >= (host12_queue() ? 2400 : 400)) flush_locked(0);
    PROFILE_STEP(render_time, 8);
    pthread_mutex_unlock(&gpu_lock);
}
