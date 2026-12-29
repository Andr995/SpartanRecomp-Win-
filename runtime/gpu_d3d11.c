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
#include "rt.h"
#include "input.h"
#include "paths.h"

static int gscale = 9;                                      /* 4 = 1x (480p), 6 = 720p, 9 = 1080p, 12 = 1440p, 18 = 2160p */
static const int res_quarters[5] = { 4, 6, 9, 12, 18 };
#define SCL(x) ((((x) * gscale) + 2) / 4)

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
    ID3D11RenderTargetView *scene_rtv;
    ID3D11ShaderResourceView *scene_srv;
    unsigned scene_draws;
    int presented;
} Target;
static Target targets[64];
static int ntargets;
static Target *active_ms_target;
/* The game shares one depth surface between the two scanout targets and
 * sometimes clears it before vblank. Track which color frame owns it. */
static Target *scene_owner;
static ID3D11DepthStencilView *scene_dsv; /* borrowed from dep_cache */
static unsigned scene_writes;
static int trace_enabled;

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
static struct { uint64_t k, hash; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; uint32_t age; } tex_cache[TEX_CACHE_SZ];
static uint32_t tex_clock;
static struct { uint64_t k; ID3D11Texture2D *tex; ID3D11DepthStencilView *dsv; ID3D11ShaderResourceView *srv; } dep_cache[DEP_CACHE_SZ];

static void clear_depth_cache(void) {
    scene_owner = NULL;
    scene_dsv = NULL;
    for (int i = 0; i < ntargets; i++) targets[i].scene_draws = 0;
    for (int i = 0; i < DEP_CACHE_SZ; i++) {
        if (dep_cache[i].srv) ID3D11ShaderResourceView_Release(dep_cache[i].srv);
        if (dep_cache[i].dsv) ID3D11DepthStencilView_Release(dep_cache[i].dsv);
        if (dep_cache[i].tex) ID3D11Texture2D_Release(dep_cache[i].tex);
        memset(&dep_cache[i], 0, sizeof dep_cache[i]);
    }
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
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, fls, 2,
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
    cb_vs_vk     = make_cbuffer(16 + 16 * 16);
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
void gpu_d3d11_lock(void)   { pthread_mutex_lock(&gpu_lock); }
void gpu_d3d11_unlock(void) { pthread_mutex_unlock(&gpu_lock); }
const char *gpu_adapter_name(void) { return adapter_desc_str; }

/* ---- pass boundaries, fences & synchronization ---- */
static void unbind_ps_srvs(void) {
    ID3D11ShaderResourceView *nulls[4] = { NULL, NULL, NULL, NULL };
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 4, nulls);
}
static void end_pass(void) {
    if (active_ms_target && active_ms_target->ms && active_ms_target->hi) {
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
    int pend = nfences > 0;
    pthread_mutex_unlock(&fence_lock);
    if (pend) gpu_wait_idle();
}
void gpu_sync(void) {
    pthread_mutex_lock(&gpu_lock);
    if (dev) wait_gpu(1);
    pthread_mutex_unlock(&gpu_lock);
}

/* ---- render targets ---- */
static Target *find_target(uint32_t addr) {
    for (int i = 0; i < ntargets; i++) if (targets[i].addr == addr) return &targets[i];
    return NULL;
}

static void release_scene(Target *tg) {
    if (scene_owner == tg) { scene_owner = NULL; scene_dsv = NULL; }
    if (tg->scene_rtv) ID3D11RenderTargetView_Release(tg->scene_rtv);
    if (tg->scene_srv) ID3D11ShaderResourceView_Release(tg->scene_srv);
    tg->scene_rtv = NULL;
    tg->scene_srv = NULL;
    tg->scene_draws = 0;
    tg->presented = 0;
}

static void release_target_gpu(Target *tg, int keep_1x) {
    release_scene(tg);
    if (active_ms_target == tg) active_ms_target = NULL;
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

static void blit_shader(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst,
                        uint32_t dst_w, uint32_t dst_h, ID3D11PixelShader *shader) {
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
    ID3D11DeviceContext_PSSetShader(ctx, shader, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &src);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &lin_clamp_smp);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    unbind_ps_srvs();
    draws_unflushed++;
}

static void blit_copy(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst, uint32_t w, uint32_t h) {
    blit_shader(src, dst, w, h, util_copy_ps);
}

static void upload_1x_from_ram(Target *tg) {
    tg->scene_draws = 0;
    if (!tg->tex1x) return;
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tg->tex1x, 0, NULL, G + tg->addr, tg->pitch, 0);
    if (tg->hi && tg->hi != tg->tex1x)
        blit_copy(tg->srv1x, tg->hi_rtv, SCL(tg->w), SCL(tg->h));
}

static void resolve_target(Target *tg) {
    if (!tg->dirty || !tg->hi || !tg->staging) return;
    end_pass();
    if (tg->hi != tg->tex1x)
        blit_copy(tg->hi_srv, tg->rtv1x, tg->w, tg->h);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)tg->staging, (ID3D11Resource *)tg->tex1x);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)tg->staging, 0, D3D11_MAP_READ, 0, &ms))) {
        size_t row = (size_t)tg->w * 4;
        for (uint32_t y = 0; y < tg->h; y++)
            memcpy(G + tg->addr + (size_t)y * tg->pitch, (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, row);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)tg->staging, 0);
    }
    tg->dirty = 0;
    tg->written = 0;
}
static void resolve_all(void) { for (int i = 0; i < ntargets; i++) resolve_target(&targets[i]); }

static Target *ensure_color_target(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height) {
    Target *tg = find_target(addr);
    if (tg && tg->hi && tg->pitch == pitch && tg->w == width && tg->h == height && tg->scale == gscale) {
        if (tg->stale) {
            upload_1x_from_ram(tg);
            tg->stale = 0;
            tg->ms_stale = 1;
        }
        return tg;
    }
    if (tg) {
        resolve_target(tg);
        release_target_gpu(tg, 0);
    } else if (ntargets < 64) {
        tg = &targets[ntargets++];
        memset(tg, 0, sizeof *tg);
    } else {
        tg = &targets[0];
        resolve_target(tg);
        release_target_gpu(tg, 0);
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
        td.Width = SCL(width); td.Height = SCL(height); td.MipLevels = 1; td.ArraySize = 1;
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

    tg->addr = addr; tg->pitch = pitch; tg->w = width; tg->h = height;
    tg->scale = gscale; tg->ms_stale = 1; tg->written = 0; tg->dirty = 0; tg->stale = 0;
    upload_1x_from_ram(tg);
    return tg;
}

static inline int ms_on(uint32_t w, uint32_t h) { return gmsaa > 1 && w >= 640 && h >= 480; }

static ID3D11RenderTargetView *ensure_ms(Target *tg) {
    uint32_t hw = SCL(tg->w), hh = SCL(tg->h);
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
    uint32_t sw = SCL(w), sh = SCL(h);
    uint64_t key = h64w(h64w(h64w(h64w(2, addr), sw), sh), ms ? gmsaa : 1);
    int free_i = -1;
    for (int i = 0; i < DEP_CACHE_SZ; i++) {
        if (dep_cache[i].tex && dep_cache[i].k == key) return dep_cache[i].dsv;
        if (!dep_cache[i].tex && free_i < 0) free_i = i;
    }
    if (!create) return NULL;
    if (free_i < 0) {
        free_i = 0;
        if (scene_dsv == dep_cache[0].dsv) { scene_owner = NULL; scene_dsv = NULL; }
        if (dep_cache[0].srv) ID3D11ShaderResourceView_Release(dep_cache[0].srv);
        ID3D11DepthStencilView_Release(dep_cache[0].dsv);
        ID3D11Texture2D_Release(dep_cache[0].tex);
        memset(&dep_cache[0], 0, sizeof dep_cache[0]);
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
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex))) {
        /* Retain regular MSAA on drivers that can't expose multisampled depth. */
        if (!ms) return NULL;
        td.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex))) return NULL;
        fprintf(stderr, "stw: multisampled depth sampling unavailable, skipping screen-space rays\n");
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvd = {0};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvd.ViewDimension = ms ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)tex, &dsvd, &dsv))) {
        ID3D11Texture2D_Release(tex);
        return NULL;
    }
    dep_cache[free_i].k = key;
    dep_cache[free_i].tex = tex;
    dep_cache[free_i].dsv = dsv;
    return dsv;
}

/* Store just the scene's depth in a single-sample R32 texture. Keep the
 * busiest pass so a late, small HUD pass cannot replace the world depth. */
static void capture_scene_depth(void) {
    Target *tg = scene_owner;
    if (!tg || scene_writes < 8 || scene_writes <= tg->scene_draws) return;
    int k = 0;
    while (k < DEP_CACHE_SZ && dep_cache[k].dsv != scene_dsv) k++;
    if (k == DEP_CACHE_SZ) return;
    int ms = ms_on(tg->w, tg->h);
    if (!dep_cache[k].srv) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(dep_cache[k].tex, &desc);
        if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC view = {0};
        view.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        view.ViewDimension = ms ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (!ms) view.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)dep_cache[k].tex,
                                                         &view, &dep_cache[k].srv))) return;
    }
    static ID3D11PixelShader *resolve;
    if (ms && !resolve) {
        static const char *src =
            "Texture2DMS<float> z: register(t0);\n"
            "float resolve_depth(float4 p: SV_Position): SV_Target {\n"
            "  uint w,h,n; z.GetDimensions(w,h,n); float d=1;\n"
            "  for(uint i=0;i<n;++i) d=min(d,z.Load(int2(p.xy),i)); return d; }\n";
        ID3DBlob *b = NULL;
        if (!compile_hlsl(src, "resolve_depth", "ps_5_0", &b)) return;
        ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &resolve);
        ID3D10Blob_Release(b);
        if (!resolve) return;
    }
    uint32_t w = SCL(tg->w), h = SCL(tg->h);
    if (!tg->scene_srv) {
        D3D11_TEXTURE2D_DESC td = {0};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D *tex = NULL;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex))) return;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tex, NULL, &tg->scene_rtv);
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &tg->scene_srv);
        ID3D11Texture2D_Release(tex);
        if (!tg->scene_rtv || !tg->scene_srv) { release_scene(tg); return; }
    }
    blit_shader(dep_cache[k].srv, tg->scene_rtv, w, h, ms ? resolve : util_copy_ps);
    tg->scene_draws = scene_writes;
}

/* Called with gpu_lock held. The returned view is borrowed for this pass. */
void *gpu_scene_depth(void *color, int enabled) {
    if (!enabled && trace_enabled)
        for (int i = 0; i < ntargets; i++) release_scene(&targets[i]);
    trace_enabled = enabled;
    if (!enabled) return NULL;
    for (int i = 0; i < ntargets; i++) {
        Target *tg = &targets[i];
        if (tg->hi_srv != color) continue;
        if (tg == scene_owner) capture_scene_depth();
        tg->presented = 1;
        return tg->scene_draws ? tg->scene_srv : NULL;
    }
    return NULL;
}

void gpu_clear_depth(uint32_t zeta_addr, uint32_t width, uint32_t height, float depth, uint32_t stencil, int mask) {
    if (!mask || !gpu_ready()) return;
    pthread_mutex_lock(&gpu_lock);
    ID3D11DepthStencilView *dsv = depth_target(zeta_addr, width, height, 1);
    if (dsv) {
        UINT fl = ((mask & 1) ? D3D11_CLEAR_DEPTH : 0) | ((mask & 2) ? D3D11_CLEAR_STENCIL : 0);
        if ((mask & 1) && scene_dsv == dsv) {
            capture_scene_depth();
            scene_owner = NULL;
            scene_dsv = NULL;
        }
        ID3D11DeviceContext_ClearDepthStencilView(ctx, dsv, fl, depth, (UINT8)stencil);
        draws_unflushed++;
    }
    pthread_mutex_unlock(&gpu_lock);
}

int gpu_clear_color(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t argb) {
    if (!gpu_ready() || !width || !height || !pitch) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    Target *tg = ensure_color_target(addr, pitch, width, height);
    if (tg && tg->hi_rtv) {
        end_pass();
        float c[4] = { ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, ((argb >> 24) & 255) / 255.f };
        tg->scene_draws = 0;
        if (scene_owner == tg) { scene_owner = NULL; scene_dsv = NULL; }
        ID3D11DeviceContext_ClearRenderTargetView(ctx, tg->hi_rtv, c);
        tg->written = 1; tg->dirty = 1; tg->ms_stale = 1;
        draws_unflushed++;
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}

int gpu_clear_color_rect(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height,
                         uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t argb) {
    if (!gpu_ready() || !width || !height || !pitch || x1 < x0 || y1 < y0) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    Target *tg = ensure_color_target(addr, pitch, width, height);
    if (tg && tg->hi_rtv) {
        end_pass();
        unbind_ps_srvs();
        if (x1 >= width) x1 = width - 1;
        if (y1 >= height) y1 = height - 1;
        uint32_t hw = SCL(width), hh = SCL(height);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &tg->hi_rtv, NULL);
        D3D11_VIEWPORT vp = { 0.f, 0.f, (float)hw, (float)hh, 0.f, 1.f };
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        D3D11_RECT sr = { (LONG)SCL(x0), (LONG)SCL(y0), (LONG)SCL(x1 + 1), (LONG)SCL(y1 + 1) };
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
        draws_unflushed++;
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}

void gpu_cpu_wrote(uint32_t addr, uint32_t bytes) {
    pthread_mutex_lock(&gpu_lock);
    for (int i = 0; i < ntargets; i++)
        if (addr < targets[i].addr + targets[i].pitch * targets[i].h && targets[i].addr < addr + bytes) {
            targets[i].stale = 1;
            targets[i].dirty = 0;
        }
    pthread_mutex_unlock(&gpu_lock);
}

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
void gpu_set_aniso(int preset) {
    if (!gpu_ready()) return;
    int a = aniso_from_preset(preset);
    pthread_mutex_lock(&gpu_lock);
    if (a != ganiso) {
        wait_gpu(1);
        ganiso = a;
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
    }
    pthread_mutex_unlock(&gpu_lock);
}

void *gpu_scanout_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t *tw, uint32_t *th) {
    void *r = NULL;
    pthread_mutex_lock(&gpu_lock);
    Target *tg = find_target(addr);
    if (tg && tg->hi_srv && tg->scale == gscale && tg->w == w && tg->h == h && !tg->stale) {
        end_pass();
        r = (void *)tg->hi_srv;
        *tw = SCL(w); *th = SCL(h);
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
        uint32_t w = SCL(tg->w), h = SCL(tg->h);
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

static ID3D11ShaderResourceView *target_texture(const GpuTex *t, int *needs_end_pass) {
    int linear32 = t->format == 0x12 || t->format == 0x1E || t->format == 0x41;
    if (!linear32) return NULL;
    Target *tg = find_target(t->addr);
    if (!tg || !tg->hi_srv || tg->pitch != t->pitch || tg->w != t->width || tg->h != t->height || tg->scale != gscale) return NULL;
    if (tg == cur_draw_tg) return NULL;   /* feedback loop: fall back to CPU snapshot */
    if (active_ms_target == tg) *needs_end_pass = 1;
    if (tg->stale) { upload_1x_from_ram(tg); tg->stale = 0; tg->ms_stale = 1; }
    tex_alias_swz = (t->format == 0x1E) ? 1u : (t->format == 0x41) ? 2u : 0u;
    return tg->hi_srv;
}

static ID3D11ShaderResourceView *get_texture(const GpuTex *t, int *needs_end_pass) {
    tex_was_alias = 0;
    tex_alias_swz = 0;
    if (!t->enabled) return white_srv;
    ID3D11ShaderResourceView *alias = target_texture(t, needs_end_pass);
    if (alias) { tex_was_alias = 1; return alias; }

    uint32_t w = t->width, h = t->height;
    for (int i = 0; i < ntargets; i++) {
        if ((targets[i].written || targets[i].dirty) &&
            t->addr < targets[i].addr + targets[i].pitch * targets[i].h &&
            targets[i].addr < t->addr + w * h * 4) {
            wait_gpu(2);
            break;
        }
    }
    uint32_t nlev = 1;
    if ((t->swizzled || t->format == 0x0C || t->format == 0x0E || t->format == 0x0F) && t->mip_levels > 1 && !t->cube) {
        uint32_t maxl = 1, m = w > h ? w : h;
        while (m > 1) { m >>= 1; maxl++; }
        nlev = t->mip_levels < maxl ? t->mip_levels : maxl;
    }
    uint64_t hash = hash_mem(G + t->addr, tex_src_bytes(t, nlev));
    uint64_t key = h64w(h64w(h64w(h64w(4, t->addr), t->format), ((uint64_t)w << 16) | h), t->pitch);

    int slot = -1, oldest = 0;
    uint32_t oldest_age = UINT32_MAX;
    uint32_t start = (uint32_t)(key % TEX_CACHE_SZ);
    for (int n = 0; n < 16; n++) {
        uint32_t idx = (start + n) % TEX_CACHE_SZ;
        if (tex_cache[idx].tex && tex_cache[idx].k == key) {
            if (tex_cache[idx].hash == hash) {
                tex_cache[idx].age = ++tex_clock;
                return tex_cache[idx].srv;
            }
            slot = (int)idx;
            break;
        }
        if (!tex_cache[idx].tex && slot < 0) slot = (int)idx;
        if (tex_cache[idx].age < oldest_age) { oldest_age = tex_cache[idx].age; oldest = (int)idx; }
    }
    if (slot < 0) slot = oldest;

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
    for (uint32_t l = 0; l < actual_lev; l++) free(allocs[l]);
    if (FAILED(hr) || !tex) return white_srv;
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);

    if (tex_cache[slot].srv) ID3D11ShaderResourceView_Release(tex_cache[slot].srv);
    if (tex_cache[slot].tex) ID3D11Texture2D_Release(tex_cache[slot].tex);
    tex_cache[slot].k = key;
    tex_cache[slot].hash = hash;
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
    uint64_t h = h64(d->vsh, 136 * 4 * sizeof(uint32_t), 1469598103934665603ull);
    h = h64w(h, (uint64_t)d->vsh_start) | 1ULL;
    uint32_t idx = (uint32_t)(h % VS_CACHE_SZ);
    for (int n = 0; n < VS_CACHE_SZ && vs_cache[idx].k; n++, idx = (idx + 1) % VS_CACHE_SZ)
        if (vs_cache[idx].k == h) return vs_cache[idx].vs;

    char *src = vsh_to_hlsl(d->vsh, d->vsh_start, 136);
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
static int vsh_length(const GpuDraw *d) {
    int n = 0;
    for (int i = d->vsh_start; i < 136; i++) { n++; if (d->vsh[i * 4 + 3] & 1) break; }
    return n;
}
static float ui_squeeze(const GpuDraw *d) {
    if (!gpu_widescreen() || d->width != 640 || d->height != 480) return 1.f;
    if (vsh_length(d) <= 11) {
        float mnx = 1e30f, mxx = -1e30f;
        for (uint32_t i = 0; i < d->nverts; i++) {
            const float *vp = d->verts + (size_t)d->indices[i] * d->vstride * 4;
            const float *p0 = (d->attr_mask & 1) ? vp : d->cur[0];
            if (p0[0] < mnx) mnx = p0[0];
            if (p0[0] > mxx) mxx = p0[0];
        }
        if (mnx <= 1.f && mxx >= 639.f) return 1.f;
    }
    return 0.75f;
}

void gpu_draw(const GpuDraw *d_in) {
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
    poll_queries_locked(0);

    ID3D11VertexShader *vs = get_vs(d);
    ID3D11PixelShader  *ps = get_ps(d);
    Target *tg = ensure_color_target(d->color_addr, d->color_pitch, d->width, d->height);
    ID3D11DepthStencilView *dsv = depth_target(d->zeta_addr, d->width, d->height, 1);
    if (!vs || !ps || !tg || !tg->hi_rtv || !dsv) {
        pthread_mutex_unlock(&gpu_lock);
        return;
    }

    /* Unbind PS textures first so D3D11 never sees an RTV/SRV hazard on target switches */
    unbind_ps_srvs();

    ID3D11ShaderResourceView *srvs[4];
    ID3D11SamplerState *smps[5];
    PshConsts k;
    memset(&k, 0, sizeof k);
    int needs_end_pass = 0;
    cur_draw_tg = tg;
    for (int i = 0; i < 4; i++) {
        int mode = (d->psh.stage_program >> (i * 5)) & 0x1F;
        int use = d->tex[i].enabled && mode != 0 && mode != 4;
        k.tex_size[i][0] = (float)d->tex[i].width;
        k.tex_size[i][1] = (float)d->tex[i].height;
        k.tex_flags[i][0] = d->tex[i].normalized;
        k.tex_flags[i][1] = use;
        srvs[i] = use ? get_texture(&d->tex[i], &needs_end_pass) : white_srv;
        k.tex_flags[i][2] = (use && tex_was_alias && q_bloomhq && gscale > 4 && d->width > d->tex[i].width && d->tex[i].width <= 320) ? 1 : 0;
        k.tex_flags[i][3] = use ? tex_alias_swz : 0;
        smps[i] = get_sampler(&d->tex[i]);
    }
    smps[4] = lin_clamp_smp;
    if (needs_end_pass) end_pass();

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

    if (trace_enabled && tg->w >= 640 && tg->h >= 480) {
        if (tg->presented) {
            tg->presented = 0;
            tg->scene_draws = 0;
            if (scene_owner == tg) { scene_owner = NULL; scene_dsv = NULL; }
        }
        if (d->depth_enable && d->depth_write && dsv) {
            if (scene_owner != tg || scene_dsv != dsv) {
                scene_owner = tg;
                scene_dsv = dsv;
                scene_writes = 0;
            }
            scene_writes++;
        }
    }

    /* Bind render targets BEFORE binding PS SRVs to satisfy D3D11 hazard tracking */
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, dsv);
    tg->written = 1;
    tg->dirty = 1;
    if (!use_ms) tg->ms_stale = 1;

    uint32_t hw = SCL(d->width), hh = SCL(d->height);
    D3D11_VIEWPORT vp = { 0.f, 0.f, (float)hw, (float)hh, 0.f, 1.f };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    {
        uint32_t cw = d->clip_w ? d->clip_w : d->width, ch = d->clip_h ? d->clip_h : d->height;
        uint32_t sx = d->clip_x, sy = d->clip_y;
        if (sx + cw > d->width) cw = d->width > sx ? d->width - sx : 0;
        if (sy + ch > d->height) ch = d->height > sy ? d->height - sy : 0;
        D3D11_RECT sr = { (LONG)SCL(sx), (LONG)SCL(sy), (LONG)SCL(sx + cw), (LONG)SCL(sy + ch) };
        ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sr);
    }

    ID3D11DeviceContext_RSSetState(ctx, get_rs_state(d, use_ms, noclamp));
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, get_ds_state(d), d->stencil_ref);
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
        ID3D11DeviceContext_OMSetBlendState(ctx, get_blend_state(d), bf, 0xFFFFFFFFu);
    }

    /* Upload vertices */
    uint32_t vbase_elem = 0;
    if (can_no_overwrite_srv) {
        size_t aligned = (vbytes + 15u) & ~(size_t)15u;
        D3D11_MAP mtype = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (vbuf_off + aligned > VRING_VERTS_BYTES) { vbuf_off = 0; mtype = D3D11_MAP_WRITE_DISCARD; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf_ring, 0, mtype, 0, &ms))) {
            memcpy((uint8_t *)ms.pData + vbuf_off, d->verts, vbytes);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf_ring, 0);
        }
        vbase_elem = (uint32_t)(vbuf_off / 16);
        vbuf_off += aligned;
    } else {
        if (vbytes > (4u << 20)) { pthread_mutex_unlock(&gpu_lock); return; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf_ring, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            memcpy(ms.pData, d->verts, vbytes);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf_ring, 0);
        }
        vbase_elem = 0;
    }

    /* Upload indices */
    uint32_t start_index = 0;
    {
        size_t aligned = (ibytes + 15u) & ~(size_t)15u;
        D3D11_MAP mtype = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (ibuf_off + aligned > VRING_IDX_BYTES) { ibuf_off = 0; mtype = D3D11_MAP_WRITE_DISCARD; }
        D3D11_MAPPED_SUBRESOURCE ms;
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)ibuf_ring, 0, mtype, 0, &ms))) {
            memcpy((uint8_t *)ms.pData + ibuf_off, d->indices, ibytes);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)ibuf_ring, 0);
        }
        start_index = (uint32_t)(ibuf_off / 4);
        ibuf_off += aligned;
    }

    /* Constant buffers */
    uint32_t aamode = (d->surface_format >> 12) & 0xF;
    float surf[8] = { (float)d->width, (float)d->height, d->clip_min, d->clip_max,
                      aamode >= 1 ? 2.f : 1.f, aamode >= 2 ? 2.f : 1.f, ui_squeeze(d), 0.f };
    struct { uint32_t mask, stride, base, pad1; float cur[16][4]; } vk = { d->attr_mask, d->vstride, vbase_elem, 0 };
    memcpy(vk.cur, d->cur, sizeof vk.cur);
    update_cbuffer(cb_vs_consts, d->consts, 192 * 16);
    update_cbuffer(cb_vs_surf, surf, sizeof surf);
    update_cbuffer(cb_vs_vk, &vk, sizeof vk);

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
    update_cbuffer(cb_ps_consts, &k, sizeof k);

    /* Bind & draw */
    ID3D11Buffer *vs_cbs[3] = { cb_vs_consts, cb_vs_surf, cb_vs_vk };
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetIndexBuffer(ctx, ibuf_ring, DXGI_FORMAT_R32_UINT, 0);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_VSSetShaderResources(ctx, 0, 1, &vbuf_srv);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 3, vs_cbs);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb_ps_consts);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 4, srvs);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 5, smps);
    ID3D11DeviceContext_DrawIndexed(ctx, d->nverts, start_index, 0);

    if (++draws_unflushed >= 400) flush_locked(0);
    pthread_mutex_unlock(&gpu_lock);
}
