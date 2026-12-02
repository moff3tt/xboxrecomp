/*
 * NV2A render back end on Direct3D 11.
 *
 * The pushbuffer executor (src/kernel/nv2a_pb_exec.c) decodes what a title
 * asks the NV2A to draw and, by default, rasterises it on the CPU into guest
 * memory. Registered as its back end (nv2a_backend.h), this draws the same
 * batches on the host GPU instead:
 *
 *   - Render targets live on the GPU, one per guest colour-surface address
 *     (B8G8R8A8 whatever the guest format), and one D24S8 depth buffer per
 *     zeta address and size. Raw NV2A depth (0..2^24-1 or 0..65535, by the
 *     zeta format) maps to 0..1.
 *   - Pixels go through one uber pixel shader that interprets the register
 *     combiners from a constant buffer -- a port of nv2a_combiner.c, rule
 *     for rule -- with the four texture stages fetched by their
 *     SHADER_STAGE_PROGRAM modes as the CPU path's rc_stage_fetch does.
 *   - Textures are decoded with nv2a_backend_decode_texture and cached by
 *     their programmed shape; the guest bytes are hashed at most once a frame
 *     to see whether the title changed them. A texture at the address of a
 *     render target samples the render target itself (render-to-texture),
 *     through a copy when it is also the target being drawn.
 *   - Frames are presented into the framebuffer window (fb_present.c), which
 *     keeps its keyboard handling, F11 fullscreen and title stats; its own
 *     presentation is switched off.
 *
 * Switches:
 *   RECOMP_GPU=d3d11        use this back end (nv2a_d3d11_install)
 *   RECOMP_GPU_SCALE=<n>    internal resolution multiplier, 1-8 (default 1)
 *   RECOMP_GPU_FILTER=point|aniso   override the title's texture filters
 *   RECOMP_GPU_CULL=0       ignore the title's face culling (the CPU path
 *                           never culls; on by default here)
 *   RECOMP_GPU_READBACK=1   copy every presented frame back to guest memory
 *                           (on by itself when RECOMP_FB_DUMP[_FLIPS] is set,
 *                           so frame dumps keep working)
 *   RECOMP_GPU_DEBUG=1      D3D11 debug layer
 *   RECOMP_PRESENT_VSYNC=1  wait for vblank in Present (default off: the
 *                           executor's flip hold already paces the title)
 *
 * ponytail: the PVIDEO overlay (fb_present.c fb_overlay) is not composited;
 * mip levels are generated on the GPU rather than read from the title's
 * chain; bump-env/dot-product stage modes read zero, as on the CPU path;
 * swizzled surfaces are not read back; partial depth clears clear the whole
 * depth buffer.
 */
#include "nv2a_d3d11.h"

#if !defined(_WIN32)
int nv2a_d3d11_install(void) { return 0; }
#else

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel/nv2a_backend.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void  xbox_FramebufferWindowSetExternalPresent(int on);
extern void *xbox_FramebufferWindowHandle(void);

/* ── HLSL ──────────────────────────────────────────────────────────────── */

static const char s_hlsl[] =
"cbuffer Draw : register(b0) {\n"
"  float4 g_vp;      /* 2/w, -2/h, 1/zmax */\n"
"  uint4  g_alpha;   /* test enable, func 0-7, ref, stage modes */\n"
"  uint4  g_rc[8];   /* colour icw, alpha icw, colour ocw, alpha ocw */\n"
"  float4 g_c0[8];\n"
"  float4 g_c1[8];\n"
"  uint4  g_fin;     /* final0, final1, has final, stage count */\n"
"  uint4  g_flags;   /* control>>8, r0.a from t0, clip-plane mode, mode */\n"
"  float4 g_fc0, g_fc1, g_fogc;\n"
"  float4 g_st[4];   /* uv scale, has texture, cube */\n"
"};\n"
"cbuffer Misc : register(b1) { float4 g_clear; float4 g_uvscale; };\n"
"Texture2D T0 : register(t0); Texture2D T1 : register(t1);\n"
"Texture2D T2 : register(t2); Texture2D T3 : register(t3);\n"
"TextureCube C0 : register(t4); TextureCube C1 : register(t5);\n"
"TextureCube C2 : register(t6); TextureCube C3 : register(t7);\n"
"SamplerState S0 : register(s0); SamplerState S1 : register(s1);\n"
"SamplerState S2 : register(s2); SamplerState S3 : register(s3);\n"
"struct VI { float4 pos : POSITION; float4 diff : DIFFUSE; float2 uv : UV;\n"
"  float4 d0 : D0; float4 d1 : D1; float4 t0 : TC0; float4 t1 : TC1;\n"
"  float4 t2 : TC2; float4 t3 : TC3; float fog : FOG; };\n"
"struct PI { float4 p : SV_Position; float4 c0 : COLOR0; float4 c1 : COLOR1;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2;\n"
"  float4 t3 : TEXCOORD3; float fog : TEXCOORD4; };\n"
"PI vs(VI i) {\n"
"  PI o;\n"
"  float rhw = i.pos.w;\n"
"  float w = (rhw > 0.0 && rhw < 1e30) ? 1.0 / rhw : 1.0;\n"
"  float2 ndc = i.pos.xy * g_vp.xy + float2(-1.0, 1.0);\n"
"  float z = saturate(i.pos.z * g_vp.z);\n"
"  o.p = float4(ndc * w, z * w, w);\n"
"  if (g_flags.w == 2) {\n"
"    o.c0 = i.d0; o.c1 = i.d1; o.t0 = i.t0; o.t1 = i.t1; o.t2 = i.t2; o.t3 = i.t3;\n"
"    o.fog = i.fog;\n"
"  } else {\n"
"    o.c0 = i.diff; o.c1 = 0; o.t0 = float4(i.uv, 0, 1); o.t1 = 0; o.t2 = 0; o.t3 = 0;\n"
"    o.fog = 1;\n"
"  }\n"
"  return o;\n"
"}\n"
"float4 samp(uint st, float2 uv, float2 gx, float2 gy) {\n"
"  if (st == 0) return T0.SampleGrad(S0, uv, gx, gy);\n"
"  if (st == 1) return T1.SampleGrad(S1, uv, gx, gy);\n"
"  if (st == 2) return T2.SampleGrad(S2, uv, gx, gy);\n"
"  return T3.SampleGrad(S3, uv, gx, gy);\n"
"}\n"
"float4 sampc(uint st, float3 d, float3 gx, float3 gy) {\n"
"  if (st == 0) return C0.SampleGrad(S0, d, gx, gy);\n"
"  if (st == 1) return C1.SampleGrad(S1, d, gx, gy);\n"
"  if (st == 2) return C2.SampleGrad(S2, d, gx, gy);\n"
"  return C3.SampleGrad(S3, d, gx, gy);\n"
"}\n"
"static float4 R[16];\n"
"float in_map(float x, uint m) {\n"
"  float p = max(x, 0.0);\n"
"  if (m == 0) return p;\n"
"  if (m == 1) return 1.0 - saturate(x);\n"
"  if (m == 2) return 2.0 * p - 1.0;\n"
"  if (m == 3) return -2.0 * p + 1.0;\n"
"  if (m == 4) return p - 0.5;\n"
"  if (m == 5) return -p + 0.5;\n"
"  if (m == 6) return x;\n"
"  return -x;\n"
"}\n"
"float3 rd_rgb(uint b) {\n"
"  float4 r = R[b & 15]; float3 v = (b & 16) ? r.aaa : r.rgb; uint m = (b >> 5) & 7;\n"
"  return float3(in_map(v.x, m), in_map(v.y, m), in_map(v.z, m));\n"
"}\n"
"float rd_a(uint b) { float4 r = R[b & 15]; return in_map((b & 16) ? r.a : r.b, (b >> 5) & 7); }\n"
"float3 map_out(float3 x, uint m) {\n"
"  if (m == 0x08) return x - 0.5;\n"
"  if (m == 0x10) return x * 2.0;\n"
"  if (m == 0x18) return (x - 0.5) * 2.0;\n"
"  if (m == 0x20) return x * 4.0;\n"
"  if (m == 0x30) return x * 0.5;\n"
"  return x;\n"
"}\n"
"float4 combine(float4 v0, float4 v1, float fog, float4 t[4]) {\n"
"  [unroll] for (uint k = 0; k < 16; k++) R[k] = 0;\n"
"  R[3] = float4(g_fogc.rgb, fog); R[4] = v0; R[5] = v1;\n"
"  R[8] = t[0]; R[9] = t[1]; R[10] = t[2]; R[11] = t[3];\n"
"  R[12].a = g_flags.y ? t[0].a : 1.0;\n"
"  [loop] for (uint s = 0; s < g_fin.w; s++) {\n"
"    uint4 w = g_rc[s];\n"
"    uint fl = w.z >> 12, afl = w.w >> 12;\n"
"    R[1] = g_c0[s]; R[2] = g_c1[s];\n"
"    bool mux = (g_flags.x & 1) ? R[12].a >= 0.5 : (((int)(R[12].a * 255.0)) & 1) != 0;\n"
"    float3 A = rd_rgb(w.x >> 24), B = rd_rgb(w.x >> 16), C = rd_rgb(w.x >> 8), D = rd_rgb(w.x);\n"
"    float aA = rd_a(w.y >> 24), aB = rd_a(w.y >> 16), aC = rd_a(w.y >> 8), aD = rd_a(w.y);\n"
"    float3 pab = (fl & 2) ? dot(A, B).xxx : A * B;\n"
"    float3 pcd = (fl & 1) ? dot(C, D).xxx : C * D;\n"
"    float3 sum = (fl & 4) ? (mux ? pcd : pab) : pab + pcd;\n"
"    uint om = fl & 0x38;\n"
"    float3 ab = clamp(map_out(pab, om), -1.0, 1.0);\n"
"    float3 cd = clamp(map_out(pcd, om), -1.0, 1.0);\n"
"    float3 ms = clamp(map_out(sum, om), -1.0, 1.0);\n"
"    float apab = aA * aB, apcd = aC * aD;\n"
"    float asum = (afl & 4) ? (mux ? apcd : apab) : apab + apcd;\n"
"    uint aom = afl & 0x38;\n"
"    float aab = clamp(map_out(apab.xxx, aom).x, -1.0, 1.0);\n"
"    float acd = clamp(map_out(apcd.xxx, aom).x, -1.0, 1.0);\n"
"    float ams = clamp(map_out(asum.xxx, aom).x, -1.0, 1.0);\n"
"    uint o;\n"
"    o = (w.z >> 4) & 15; if (o) { R[o].rgb = ab; if (fl & 0x80) R[o].a = ab.b; }\n"
"    o = w.z & 15;        if (o) { R[o].rgb = cd; if (fl & 0x40) R[o].a = cd.b; }\n"
"    o = (w.z >> 8) & 15; if (o) R[o].rgb = ms;\n"
"    o = (w.w >> 4) & 15; if (o) R[o].a = aab;\n"
"    o = w.w & 15;        if (o) R[o].a = acd;\n"
"    o = (w.w >> 8) & 15; if (o) R[o].a = ams;\n"
"    R[0] = 0;\n"
"  }\n"
"  float4 r;\n"
"  if (g_fin.z) {\n"
"    uint f0 = g_fin.x, f1 = g_fin.y, ff = f1 & 255;\n"
"    R[1] = g_fc0; R[2] = g_fc1;\n"
"    float3 a = (ff & 0x40) ? 1.0 - R[5].rgb : R[5].rgb;\n"
"    float3 b = (ff & 0x20) ? 1.0 - R[12].rgb : R[12].rgb;\n"
"    R[14] = float4((ff & 0x80) ? saturate(a + b) : a + b, 0.0);\n"
"    float3 E = rd_rgb(f1 >> 24), F = rd_rgb(f1 >> 16);\n"
"    R[15] = float4(E * F, 0.0);\n"
"    float3 A = rd_rgb(f0 >> 24), B = rd_rgb(f0 >> 16), C = rd_rgb(f0 >> 8), D = rd_rgb(f0);\n"
"    r = float4(D + C * (1.0 - A) + B * A, rd_a(f1 >> 8));\n"
"  } else {\n"
"    r = R[12];\n"
"  }\n"
"  return saturate(r);\n"
"}\n"
"float4 ps(PI i) : SV_Target {\n"
"  float4 o;\n"
"  if (g_flags.w == 2) {\n"
"    float4 tc[4] = { i.t0, i.t1, i.t2, i.t3 };\n"
"    float4 t[4];\n"
"    bool kill = false;\n"
"    [unroll] for (uint st = 0; st < 4; st++) {\n"
"      uint mode = (g_alpha.w >> (st * 5)) & 31;\n"
"      float4 c = tc[st];\n"
"      float q = c.w != 0.0 ? c.w : 1.0;\n"
"      float2 uv = (mode == 3 ? c.xy : c.xy / q) * g_st[st].xy;\n"
"      float2 gx = ddx(uv), gy = ddy(uv);\n"
"      float3 dgx = ddx(c.xyz), dgy = ddy(c.xyz);\n"
"      float4 r = 0;\n"
"      if (mode == 0) r = float4(0, 0, 0, 1);\n"
"      else if (mode == 1 || mode == 2 || mode == 3) {\n"
"        if (mode == 3 && g_st[st].w > 0) r = sampc(st, c.xyz, dgx, dgy);\n"
"        else r = g_st[st].z > 0 ? samp(st, uv, gx, gy) : 1.0;\n"
"      } else if (mode == 4) r = saturate(c);\n"
"      else if (mode == 5) {\n"
"        [unroll] for (uint j = 0; j < 4; j++) {\n"
"          bool ge = ((g_flags.z >> (st * 4 + j)) & 1) != 0;\n"
"          if (ge ? c[j] >= 0.0 : c[j] < 0.0) kill = true;\n"
"        }\n"
"      }\n"
"      t[st] = r;\n"
"    }\n"
"    if (kill) discard;\n"
"    o = combine(i.c0, i.c1, i.fog, t);\n"
"  } else if (g_flags.w == 1) {\n"
"    o = i.c0 * T0.Sample(S0, i.t0.xy * g_st[0].xy);\n"
"  } else {\n"
"    o = i.c0;\n"
"  }\n"
"  if (g_alpha.x) {\n"
"    int v = (int)(o.a * 255.0 + 0.5), r = (int)g_alpha.z; uint f = g_alpha.y; bool ok;\n"
"    if (f == 0) ok = false; else if (f == 1) ok = v < r; else if (f == 2) ok = v == r;\n"
"    else if (f == 3) ok = v <= r; else if (f == 4) ok = v > r; else if (f == 5) ok = v != r;\n"
"    else if (f == 6) ok = v >= r; else ok = true;\n"
"    if (!ok) discard;\n"
"  }\n"
"  return o;\n"
"}\n"
"struct FI { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
"FI vs_full(uint id : SV_VertexID) {\n"
"  FI o; float2 q = float2((id << 1) & 2, id & 2);\n"
"  o.uv = q; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o;\n"
"}\n"
"float4 ps_clear(FI i) : SV_Target { return g_clear; }\n"
"float4 ps_present(FI i) : SV_Target { return float4(T0.Sample(S0, i.uv * g_uvscale.xy).rgb, 1); }\n";

/* Mirrors cbuffer Draw. */
typedef struct {
    float    vp[4];
    uint32_t alpha[4];
    uint32_t rc[8][4];
    float    c0[8][4], c1[8][4];
    uint32_t fin[4];
    uint32_t flags[4];
    float    fc0[4], fc1[4], fogc[4];
    float    st[4][4];
} DrawCB;

typedef struct { float clear[4]; float uvscale[4]; } MiscCB;

/* ── Device ────────────────────────────────────────────────────────────── */

#define VB_BYTES (16u << 20)

static ID3D11Device             *s_dev;
static ID3D11DeviceContext      *s_ctx;
static ID3D11VertexShader       *s_vs, *s_vs_full;
static ID3D11PixelShader        *s_ps, *s_ps_clear, *s_ps_present;
static ID3D11InputLayout        *s_layout;
static ID3D11Buffer             *s_vb, *s_cb, *s_cb_misc;
static uint32_t                  s_vb_pos = VB_BYTES;
static ID3D11RasterizerState    *s_rs[3];          /* cull none, front, back */
static ID3D11SamplerState       *s_samp_linear;
static ID3D11DepthStencilState  *s_ds_off;
static ID3D11BlendState         *s_bs_opaque;
static int                       s_failed;
static uint32_t                  s_scale = 1;
static uint32_t                  s_frame;
static uint32_t                  s_draw_seq;
static int                       s_filter_override; /* 0 title, 1 point, 2 aniso */
static int                       s_cull;
static int                       s_vsync;
/* The swap chain was made with ALLOW_TEARING: Present(0) then never waits
 * for the compositor. Without it a flip-model Present(0) blocks the executor
 * -- the thread that is the emulated GPU -- until DWM hands a buffer back,
 * up to a host refresh, on a clock unrelated to the guest's vblank (11% of
 * the executor in JSRF's attract demo). */
static UINT                      s_tear_flags;

static IDXGISwapChain1          *s_chain;
static ID3D11RenderTargetView   *s_back_rtv;
static uint32_t                  s_bw, s_bh;
static HWND                      s_hwnd;

static void d3d_log(const char *what, HRESULT hr)
{
    fprintf(stderr, "  [GPU-D3D11] %s failed (0x%08lX)\n", what, (unsigned long)hr);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(s_hlsl, sizeof s_hlsl - 1, "nv2a_d3d11", NULL, NULL,
                            entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "  [GPU-D3D11] shader %s: %s\n", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "failed");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

static int make_vs(const char *entry, ID3D11VertexShader **out, ID3DBlob **keep)
{
    ID3DBlob *b = compile(entry, "vs_5_0");
    HRESULT hr;
    if (!b)
        return 0;
    hr = ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                         ID3D10Blob_GetBufferSize(b), NULL, out);
    if (keep && SUCCEEDED(hr))
        *keep = b;
    else
        ID3D10Blob_Release(b);
    return SUCCEEDED(hr);
}

static int make_ps(const char *entry, ID3D11PixelShader **out)
{
    ID3DBlob *b = compile(entry, "ps_5_0");
    HRESULT hr;
    if (!b)
        return 0;
    hr = ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                        ID3D10Blob_GetBufferSize(b), NULL, out);
    ID3D10Blob_Release(b);
    return SUCCEEDED(hr);
}

static int make_buffer(UINT bytes, UINT bind, ID3D11Buffer **out)
{
    D3D11_BUFFER_DESC d;
    memset(&d, 0, sizeof d);
    d.ByteWidth = bytes;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = bind;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, out));
}

static int ensure_device(void)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    ID3DBlob *vsb = NULL;
    HRESULT hr;
    int k;

    if (s_failed)
        return 0;
    if (s_dev)
        return 1;
    s_failed = 1;                       /* until everything below succeeds */
    if (getenv("RECOMP_GPU_DEBUG"))
        flags |= D3D11_CREATE_DEVICE_DEBUG;
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, &fl, 1,
                           D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
        fprintf(stderr, "  [GPU-D3D11] no debug layer; continuing without\n");
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                               D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    }
    if (FAILED(hr)) {
        d3d_log("D3D11CreateDevice", hr);
        return 0;
    }
    if (!make_vs("vs", &s_vs, &vsb) || !make_vs("vs_full", &s_vs_full, NULL)
        || !make_ps("ps", &s_ps) || !make_ps("ps_clear", &s_ps_clear)
        || !make_ps("ps_present", &s_ps_present)) {
        if (vsb) ID3D10Blob_Release(vsb);
        return 0;
    }
    {
        /* HLSL's "TC1" is semantic TC, index 1: a layout names them apart. */
#define EL(name, idx, fmt, field) { name, idx, fmt, 0, (UINT)offsetof(Nv2aVertex, field), \
                                    D3D11_INPUT_PER_VERTEX_DATA, 0 }
        D3D11_INPUT_ELEMENT_DESC el[] = {
            EL("POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, x),
            EL("DIFFUSE",  0, DXGI_FORMAT_B8G8R8A8_UNORM,     diffuse),
            EL("UV",       0, DXGI_FORMAT_R32G32_FLOAT,       u),
            EL("D",        0, DXGI_FORMAT_R32G32B32A32_FLOAT, d0),
            EL("D",        1, DXGI_FORMAT_R32G32B32A32_FLOAT, d1),
            EL("TC",       0, DXGI_FORMAT_R32G32B32A32_FLOAT, tex[0]),
            EL("TC",       1, DXGI_FORMAT_R32G32B32A32_FLOAT, tex[1]),
            EL("TC",       2, DXGI_FORMAT_R32G32B32A32_FLOAT, tex[2]),
            EL("TC",       3, DXGI_FORMAT_R32G32B32A32_FLOAT, tex[3]),
            EL("FOG",      0, DXGI_FORMAT_R32_FLOAT,          fog),
        };
#undef EL
        hr = ID3D11Device_CreateInputLayout(s_dev, el, (UINT)(sizeof el / sizeof el[0]),
                                            ID3D10Blob_GetBufferPointer(vsb),
                                            ID3D10Blob_GetBufferSize(vsb), &s_layout);
        ID3D10Blob_Release(vsb);
        if (FAILED(hr)) {
            d3d_log("CreateInputLayout", hr);
            return 0;
        }
    }
    if (!make_buffer(VB_BYTES, D3D11_BIND_VERTEX_BUFFER, &s_vb)
        || !make_buffer(sizeof(DrawCB), D3D11_BIND_CONSTANT_BUFFER, &s_cb)
        || !make_buffer(sizeof(MiscCB), D3D11_BIND_CONSTANT_BUFFER, &s_cb_misc)) {
        d3d_log("CreateBuffer", E_FAIL);
        return 0;
    }
    for (k = 0; k < 3; k++) {
        D3D11_RASTERIZER_DESC r;
        memset(&r, 0, sizeof r);
        r.FillMode = D3D11_FILL_SOLID;
        r.CullMode = k == 0 ? D3D11_CULL_NONE : k == 1 ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
        r.FrontCounterClockwise = TRUE;      /* see draw: winding is fixed up there */
        r.DepthClipEnable = FALSE;           /* NV2A clamps; the executor clips near */
        r.ScissorEnable = TRUE;
        if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &r, &s_rs[k])))
            return 0;
    }
    {
        D3D11_SAMPLER_DESC sd;
        D3D11_DEPTH_STENCIL_DESC dd;
        D3D11_BLEND_DESC bd;
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        memset(&dd, 0, sizeof dd);
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &sd, &s_samp_linear))
            || FAILED(ID3D11Device_CreateDepthStencilState(s_dev, &dd, &s_ds_off))
            || FAILED(ID3D11Device_CreateBlendState(s_dev, &bd, &s_bs_opaque)))
            return 0;
    }
    s_failed = 0;
    fprintf(stderr, "  [GPU-D3D11] device ready (internal scale %ux)\n", s_scale);
    return 1;
}

/* ── Render targets and depth buffers ──────────────────────────────────── */

#define MAX_RT 32
#define MAX_ZB 16

typedef struct {
    uint32_t va, w, h;                  /* unscaled pixels */
    uint32_t bpp, fmt, swizzled, has_alpha;
    uint32_t region_w, region_h, aa_sx, aa_sy;
    uint32_t last_frame;
    uint64_t mem_hash;                  /* guest bytes under it, when last known */
    ID3D11Texture2D          *tex;
    ID3D11RenderTargetView   *rtv;
    ID3D11ShaderResourceView *srv;
    ID3D11Texture2D          *copy;     /* sampled while bound: a snapshot */
    ID3D11ShaderResourceView *copy_srv;
    uint32_t copy_seq;
} Rt;

typedef struct {
    uint32_t va, w, h, last_frame;      /* w, h scaled */
    ID3D11Texture2D        *tex;
    ID3D11DepthStencilView *dsv;
} Zb;

static Rt s_rts[MAX_RT];
static Zb s_zbs[MAX_ZB];

/* A change detector, not a checksum: four independent lanes so the
 * multiplies overlap (one serial chain ran at ~1.5 bytes a cycle, and every
 * texture a frame uses is hashed once per frame: 11% of the executor). */
static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ (uint64_t)n, h1 = 0xC2B2AE3D27D4EB4Full;
    uint64_t h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    size_t i;
    for (i = 0; i + 32 <= n; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        h0 = (h0 ^ w[0]) * 0x100000001B3ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ w[1]) * 0x100000001B3ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ w[2]) * 0x100000001B3ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ w[3]) * 0x100000001B3ull; h3 ^= h3 >> 29;
    }
    for (; i < n; i++)
        h0 = (h0 ^ p[i]) * 0x100000001B3ull;
    h0 ^= h1 * 0x9E3779B97F4A7C15ull;
    h0 ^= h2 * 0xC2B2AE3D27D4EB4Full;
    h0 ^= h3 * 0x165667B19E3779F9ull;
    return h0 ^ (h0 >> 31);
}

/* A render target's guest memory is not written while the GPU owns it, so
 * if those bytes change the title has reused the memory for something else
 * (a texture it uploads there): the render target is stale. */
static uint64_t rt_mem_hash(const Rt *rt)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + rt->va;
    return hash_bytes(mem, 256);
}

static void rt_release(Rt *rt)
{
    if (rt->copy_srv) ID3D11ShaderResourceView_Release(rt->copy_srv);
    if (rt->copy)     ID3D11Texture2D_Release(rt->copy);
    if (rt->srv)      ID3D11ShaderResourceView_Release(rt->srv);
    if (rt->rtv)      ID3D11RenderTargetView_Release(rt->rtv);
    if (rt->tex)      ID3D11Texture2D_Release(rt->tex);
    memset(rt, 0, sizeof *rt);
}

static int make_color_tex(uint32_t w, uint32_t h, UINT bind, ID3D11Texture2D **tex)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, tex));
}

static int rt_create(Rt *rt, uint32_t w, uint32_t h)
{
    if (!make_color_tex(w * s_scale, h * s_scale,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &rt->tex)
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)rt->tex,
                                                      NULL, &rt->rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)rt->tex,
                                                        NULL, &rt->srv)))
        return 0;
    rt->w = w;
    rt->h = h;
    return 1;
}

static Rt *rt_find(uint32_t va)
{
    int i;
    for (i = 0; i < MAX_RT; i++)
        if (s_rts[i].tex && s_rts[i].va == va)
            return &s_rts[i];
    return NULL;
}

static Rt *rt_get(const Nv2aSurface *s)
{
    uint32_t w, h, fmt = s->format & 0xF;
    Rt *rt = rt_find(s->color_va);
    int i;

    if (!s->bytes_per_pixel || (!s->pitch && !s->swizzled))
        return NULL;
    w = s->swizzled ? 1u << ((s->format >> 16) & 0xF) : s->pitch / s->bytes_per_pixel;
    h = s->swizzled ? 1u << ((s->format >> 24) & 0xF) : s->clip_y + s->height;
    if (w < s->clip_x + s->width)
        w = s->clip_x + s->width;
    if (!w || !h || w > 4096 || h > 4096)
        return NULL;

    if (rt && (w > rt->w || h > rt->h)) {
        /* Grown (a taller clip than before): a bigger target, old pixels kept. */
        Rt old = *rt;
        D3D11_BOX box;
        memset(rt, 0, sizeof *rt);
        if (!rt_create(rt, w > old.w ? w : old.w, h > old.h ? h : old.h)) {
            rt_release(&old);
            rt_release(rt);
            return NULL;
        }
        box.left = 0; box.top = 0; box.front = 0;
        box.right = old.w * s_scale; box.bottom = old.h * s_scale; box.back = 1;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)rt->tex, 0, 0, 0, 0,
                                                  (ID3D11Resource *)old.tex, 0, &box);
        rt->va = old.va;
        rt->region_w = old.region_w; rt->region_h = old.region_h;
        rt->mem_hash = old.mem_hash;
        rt_release(&old);
    }
    if (!rt) {
        Rt *victim = NULL;
        for (i = 0; i < MAX_RT; i++)
            if (!s_rts[i].tex) { victim = &s_rts[i]; break; }
        if (!victim) {
            victim = &s_rts[0];
            for (i = 1; i < MAX_RT; i++)
                if (s_rts[i].last_frame < victim->last_frame)
                    victim = &s_rts[i];
            rt_release(victim);
        }
        rt = victim;
        if (!rt_create(rt, w, h)) {
            rt_release(rt);
            d3d_log("render target", E_FAIL);
            return NULL;
        }
        rt->va = s->color_va;
        rt->mem_hash = rt_mem_hash(rt);
        {
            static const float zero[4] = {0, 0, 0, 0};
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, zero);
        }
    }
    rt->bpp = s->bytes_per_pixel;
    rt->fmt = fmt;
    rt->swizzled = s->swizzled;
    /* Colour formats 0x1-0x7 are X1R5G5B5, R5G6B5 and X8R8G8B8 variants: no
     * alpha channel to read back as destination alpha. */
    rt->has_alpha = !(fmt >= 1 && fmt <= 7);
    rt->aa_sx = s->aa_sx ? s->aa_sx : 1;
    rt->aa_sy = s->aa_sy ? s->aa_sy : 1;
    rt->region_w = s->clip_x + s->width;
    rt->region_h = s->clip_y + s->height;
    rt->last_frame = s_frame;
    return rt;
}

static Zb *zb_get(uint32_t va, uint32_t w, uint32_t h)
{
    D3D11_TEXTURE2D_DESC td;
    Zb *z = NULL;
    int i;

    for (i = 0; i < MAX_ZB; i++)
        if (s_zbs[i].tex && s_zbs[i].va == va && s_zbs[i].w == w && s_zbs[i].h == h) {
            s_zbs[i].last_frame = s_frame;
            return &s_zbs[i];
        }
    for (i = 0; i < MAX_ZB && !z; i++)
        if (!s_zbs[i].tex)
            z = &s_zbs[i];
    if (!z) {
        z = &s_zbs[0];
        for (i = 1; i < MAX_ZB; i++)
            if (s_zbs[i].last_frame < z->last_frame)
                z = &s_zbs[i];
        ID3D11DepthStencilView_Release(z->dsv);
        ID3D11Texture2D_Release(z->tex);
        memset(z, 0, sizeof *z);
    }
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &z->tex))
        || FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)z->tex,
                                                      NULL, &z->dsv))) {
        if (z->tex) ID3D11Texture2D_Release(z->tex);
        memset(z, 0, sizeof *z);
        return NULL;
    }
    z->va = va; z->w = w; z->h = h; z->last_frame = s_frame;
    ID3D11DeviceContext_ClearDepthStencilView(s_ctx, z->dsv,
                                              D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    return z;
}

/* ── Textures ──────────────────────────────────────────────────────────── */

#define MAX_TEX     2048
#define TEX_BUCKETS 1024

typedef struct {
    Nv2aTexture key;                    /* the fields that shape the image */
    uint64_t hash;
    uint32_t checked_frame, used_frame;
    int next;                           /* bucket chain, -1 ends */
    int mips;
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} Tex;

static Tex s_tex[MAX_TEX];
static int s_tex_bucket[TEX_BUCKETS];
static int s_tex_free[MAX_TEX], s_tex_nfree = -1;

static void tex_init(void)
{
    int i;
    for (i = 0; i < TEX_BUCKETS; i++)
        s_tex_bucket[i] = -1;
    for (i = 0; i < MAX_TEX; i++)
        s_tex_free[i] = MAX_TEX - 1 - i;
    s_tex_nfree = MAX_TEX;
}

static int tex_key_eq(const Nv2aTexture *a, const Nv2aTexture *b)
{
    return a->offset == b->offset && a->width == b->width && a->height == b->height
        && a->pitch == b->pitch && a->color == b->color && a->palette == b->palette
        && a->cube == b->cube && a->levels == b->levels;
}

static unsigned tex_bucket(const Nv2aTexture *t)
{
    uint32_t h = t->offset * 2654435761u ^ (t->color << 24) ^ (t->width << 12) ^ t->height;
    return (h ^ (h >> 15)) % TEX_BUCKETS;
}

static void tex_release(Tex *e)
{
    if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex) ID3D11Texture2D_Release(e->tex);
    e->srv = NULL;
    e->tex = NULL;
}

/* Frees every texture unused for `age` frames. */
static void tex_sweep(uint32_t age)
{
    int b;
    for (b = 0; b < TEX_BUCKETS; b++) {
        int *link = &s_tex_bucket[b];
        while (*link >= 0) {
            Tex *e = &s_tex[*link];
            if (s_frame - e->used_frame > age) {
                int idx = *link;
                *link = e->next;
                tex_release(e);
                s_tex_free[s_tex_nfree++] = idx;
            } else {
                link = &e->next;
            }
        }
    }
}

static uint64_t tex_guest_hash(const Nv2aTexture *t)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = nv2a_backend_texture_bytes(t);
    uint64_t h;
    if (!bytes)
        bytes = t->pitch * t->height;
    h = hash_bytes(mem + t->offset, bytes);
    if (t->palette)
        h ^= hash_bytes(mem + t->palette, 1024) * 31;
    return h;
}

static int tex_upload(Tex *e)
{
    const Nv2aTexture *t = &e->key;
    uint32_t faces = t->cube ? 6 : 1, f, w = t->width, h = t->height;
    uint32_t *pix = (uint32_t *)malloc((size_t)w * h * 4 * faces);
    D3D11_TEXTURE2D_DESC td;
    int ok = 1;

    if (!pix)
        return 0;
    for (f = 0; f < faces && ok; f++) {
        Nv2aTexture face = *t;
        face.offset = t->offset + f * t->face_stride;
        ok = nv2a_backend_decode_texture(&face, pix + (size_t)w * h * f);
    }
    if (!ok) {
        free(pix);
        return 0;
    }
    if (!e->tex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&td, 0, sizeof td);
        td.Width = w; td.Height = h;
        td.MipLevels = e->mips ? 0 : 1;
        td.ArraySize = faces;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (e->mips ? D3D11_BIND_RENDER_TARGET : 0);
        td.MiscFlags = (e->mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0)
                     | (t->cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0);
        memset(&sd, 0, sizeof sd);
        sd.Format = td.Format;
        if (t->cube) {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            sd.TextureCube.MipLevels = (UINT)-1;
        } else {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = (UINT)-1;
        }
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &e->tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)e->tex,
                                                            &sd, &e->srv))) {
            tex_release(e);
            free(pix);
            return 0;
        }
    }
    {
        UINT mipcount = 1;
        if (e->mips) {
            ID3D11Texture2D_GetDesc(e->tex, &td);
            mipcount = td.MipLevels;
        }
        for (f = 0; f < faces; f++)
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex,
                                                  f * mipcount, NULL,
                                                  pix + (size_t)w * h * f, w * 4, 0);
    }
    if (e->mips)
        ID3D11DeviceContext_GenerateMips(s_ctx, e->srv);
    free(pix);
    return 1;
}

static int tex_wants_mips(const Nv2aTexture *t)
{
    uint32_t min = (t->filter >> 16) & 0xFF;
    return t->levels > 1 && min >= 3 && t->width > 1 && t->height > 1;
}

static ID3D11ShaderResourceView *tex_get(const Nv2aTexture *t)
{
    unsigned b;
    int i;
    Tex *e = NULL;

    if (s_tex_nfree < 0)
        tex_init();
    if (!t->width || !t->height || t->width > 4096 || t->height > 4096)
        return NULL;
    b = tex_bucket(t);
    for (i = s_tex_bucket[b]; i >= 0; i = s_tex[i].next)
        if (tex_key_eq(&s_tex[i].key, t)) {
            e = &s_tex[i];
            break;
        }
    if (!e) {
        if (!s_tex_nfree)
            tex_sweep(2);
        if (!s_tex_nfree)
            tex_sweep(0);
        if (!s_tex_nfree)
            return NULL;
        i = s_tex_free[--s_tex_nfree];
        e = &s_tex[i];
        memset(e, 0, sizeof *e);
        e->key = *t;
        e->mips = tex_wants_mips(t);
        e->next = s_tex_bucket[b];
        s_tex_bucket[b] = i;
        e->hash = tex_guest_hash(t);
        e->checked_frame = s_frame;
        if (!tex_upload(e))
            tex_release(e);
    } else if (e->checked_frame != s_frame) {
        uint64_t h = tex_guest_hash(t);
        e->checked_frame = s_frame;
        if (h != e->hash || !e->tex) {
            e->hash = h;
            e->key = *t;
            if (!tex_upload(e))
                tex_release(e);
        }
    }
    e->used_frame = s_frame;
    return e->srv;
}

/* ── State objects ─────────────────────────────────────────────────────── */

#define STATE_CACHE 128

static struct { D3D11_BLEND_DESC d; ID3D11BlendState *o; } s_bsc[STATE_CACHE];
static int s_nbsc;
static struct { D3D11_DEPTH_STENCIL_DESC d; ID3D11DepthStencilState *o; } s_dsc[STATE_CACHE];
static int s_ndsc;
static struct { D3D11_SAMPLER_DESC d; ID3D11SamplerState *o; } s_ssc[STATE_CACHE];
static int s_nssc;

static ID3D11BlendState *blend_state(const D3D11_BLEND_DESC *d)
{
    int i;
    for (i = 0; i < s_nbsc; i++)
        if (!memcmp(&s_bsc[i].d, d, sizeof *d))
            return s_bsc[i].o;
    if (s_nbsc == STATE_CACHE) {
        for (i = 0; i < s_nbsc; i++)
            ID3D11BlendState_Release(s_bsc[i].o);
        s_nbsc = 0;
    }
    if (FAILED(ID3D11Device_CreateBlendState(s_dev, d, &s_bsc[s_nbsc].o)))
        return s_bs_opaque;
    s_bsc[s_nbsc].d = *d;
    return s_bsc[s_nbsc++].o;
}

static ID3D11DepthStencilState *depth_state(const D3D11_DEPTH_STENCIL_DESC *d)
{
    int i;
    for (i = 0; i < s_ndsc; i++)
        if (!memcmp(&s_dsc[i].d, d, sizeof *d))
            return s_dsc[i].o;
    if (s_ndsc == STATE_CACHE) {
        for (i = 0; i < s_ndsc; i++)
            ID3D11DepthStencilState_Release(s_dsc[i].o);
        s_ndsc = 0;
    }
    if (FAILED(ID3D11Device_CreateDepthStencilState(s_dev, d, &s_dsc[s_ndsc].o)))
        return s_ds_off;
    s_dsc[s_ndsc].d = *d;
    return s_dsc[s_ndsc++].o;
}

static ID3D11SamplerState *sampler_state(const D3D11_SAMPLER_DESC *d)
{
    int i;
    for (i = 0; i < s_nssc; i++)
        if (!memcmp(&s_ssc[i].d, d, sizeof *d))
            return s_ssc[i].o;
    if (s_nssc == STATE_CACHE) {
        for (i = 0; i < s_nssc; i++)
            ID3D11SamplerState_Release(s_ssc[i].o);
        s_nssc = 0;
    }
    if (FAILED(ID3D11Device_CreateSamplerState(s_dev, d, &s_ssc[s_nssc].o)))
        return s_samp_linear;
    s_ssc[s_nssc].d = *d;
    return s_ssc[s_nssc++].o;
}

static D3D11_BLEND map_blend(uint32_t f, int alpha_slot, int dst_alpha)
{
    switch (f) {
    case 0x0000: return D3D11_BLEND_ZERO;
    case 0x0001: return D3D11_BLEND_ONE;
    case 0x0300: return alpha_slot ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return alpha_slot ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return dst_alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_ONE;
    case 0x0305: return dst_alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_ZERO;
    case 0x0306: return alpha_slot ? (dst_alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_ONE)
                                   : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return alpha_slot ? (dst_alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_ZERO)
                                   : D3D11_BLEND_INV_DEST_COLOR;
    case 0x0308: return alpha_slot ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return D3D11_BLEND_ONE;
    }
}

static D3D11_BLEND_OP map_blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: case 0xF005: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

static D3D11_COMPARISON_FUNC map_cmp(uint32_t f)
{
    return (f >= 0x200 && f <= 0x207) ? (D3D11_COMPARISON_FUNC)(f - 0x200 + 1)
                                      : D3D11_COMPARISON_ALWAYS;
}

static D3D11_STENCIL_OP map_sop(uint32_t op)
{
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

static UINT8 map_write_mask(uint32_t m)
{
    return (UINT8)(((m & 0x00010000u) ? D3D11_COLOR_WRITE_ENABLE_RED : 0)
                 | ((m & 0x00000100u) ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0)
                 | ((m & 0x00000001u) ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0)
                 | ((m & 0x01000000u) ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
}

static D3D11_TEXTURE_ADDRESS_MODE map_addr(uint32_t a, int border)
{
    switch (a) {
    case 1:  return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2:  return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 4:  return border ? D3D11_TEXTURE_ADDRESS_BORDER : D3D11_TEXTURE_ADDRESS_CLAMP;
    case 6:  return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;
    }
}

static void unpack(uint32_t argb, float o[4])
{
    o[0] = (float)((argb >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((argb >>  8) & 0xFF) / 255.0f;
    o[2] = (float)( argb        & 0xFF) / 255.0f;
    o[3] = (float)( argb >> 24        ) / 255.0f;
}

static ID3D11SamplerState *texture_sampler(const Nv2aTexture *t, int has_mips)
{
    D3D11_SAMPLER_DESC d;
    uint32_t min = (t->filter >> 16) & 0xFF, mag = (t->filter >> 24) & 0xF;
    int min_lin = min == 2 || min == 4 || min == 6;
    int mip_lin = min == 5 || min == 6;
    int mag_lin = mag >= 2;
    static const D3D11_FILTER F[8] = {
        D3D11_FILTER_MIN_MAG_MIP_POINT,              /* min mag mip */
        D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR,
        D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT,
        D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR,
        D3D11_FILTER_MIN_LINEAR_MAG_MIP_POINT,
        D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
        D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
        D3D11_FILTER_MIN_MAG_MIP_LINEAR,
    };

    memset(&d, 0, sizeof d);
    d.Filter = F[(min_lin << 2) | (mag_lin << 1) | mip_lin];
    if (s_filter_override == 1)
        d.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    else if (s_filter_override == 2) {
        d.Filter = D3D11_FILTER_ANISOTROPIC;
        d.MaxAnisotropy = 16;
    }
    d.AddressU = map_addr(t->addr_u, (int)t->border_color);
    d.AddressV = map_addr(t->addr_v, (int)t->border_color);
    d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    unpack(t->border, d.BorderColor);
    d.ComparisonFunc = D3D11_COMPARISON_NEVER;
    d.MaxLOD = has_mips ? D3D11_FLOAT32_MAX : 0.0f;
    return sampler_state(&d);
}

/* ── Drawing ───────────────────────────────────────────────────────────── */

/* A render target being sampled is first checked against its guest memory:
 * changed bytes mean the title put something else there. */
static Rt *rt_for_texture(uint32_t va, const Rt *bound)
{
    Rt *rt = rt_find(va);
    if (rt && rt != bound && rt_mem_hash(rt) != rt->mem_hash) {
        rt_release(rt);
        return NULL;
    }
    return rt;
}

/* What stage `st` samples, and the scale that turns its coordinates into
 * 0..1. `texel_uv`: the coordinates are in texels whatever the format (the
 * fixed uv of a non-combiner batch). */
static void bind_stage(int st, const Nv2aTexture *t, Rt *bound, int texel_uv,
                       ID3D11ShaderResourceView **srv2d, ID3D11ShaderResourceView **srvcube,
                       ID3D11SamplerState **samp, float out[4])
{
    Rt *src;
    int rect;

    out[0] = out[1] = 1.0f; out[2] = 0.0f; out[3] = 0.0f;
    *samp = s_samp_linear;
    if (!t)
        return;
    rect = texel_uv || t->rect;
    src = t->cube ? NULL : rt_for_texture(t->offset, bound);
    if (src) {
        /* Render to texture: the texture's texels are the target's pixels
         * from (0,0). */
        float tw = rect ? 1.0f : (float)t->width, th = rect ? 1.0f : (float)t->height;
        out[0] = tw / (float)src->w;
        out[1] = th / (float)src->h;
        out[2] = 1.0f;
        if (src == bound) {
            if (!src->copy) {
                if (!make_color_tex(src->w * s_scale, src->h * s_scale,
                                    D3D11_BIND_SHADER_RESOURCE, &src->copy)
                    || FAILED(ID3D11Device_CreateShaderResourceView(
                           s_dev, (ID3D11Resource *)src->copy, NULL, &src->copy_srv))) {
                    out[2] = 0.0f;
                    return;
                }
                src->copy_seq = 0;
            }
            if (src->copy_seq != s_draw_seq) {
                ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)src->copy,
                                                 (ID3D11Resource *)src->tex);
                src->copy_seq = s_draw_seq;
            }
            srv2d[st] = src->copy_srv;
        } else {
            srv2d[st] = src->srv;
        }
        *samp = texture_sampler(t, 0);
        return;
    }
    {
        ID3D11ShaderResourceView *v = tex_get(t);
        if (!v)
            return;
        if (t->cube)
            srvcube[st] = v;
        else
            srv2d[st] = v;
        out[0] = rect ? 1.0f / (float)t->width : 1.0f;
        out[1] = rect ? 1.0f / (float)t->height : 1.0f;
        out[2] = 1.0f;
        out[3] = t->cube ? 1.0f : 0.0f;
        *samp = texture_sampler(t, tex_wants_mips(t));
    }
}

static void set_target(Rt *rt, Zb *zb, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rt->rtv, zb ? zb->dsv : NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)(rt->w * s_scale);
    vp.Height = (float)(rt->h * s_scale);
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    sc.left = (LONG)(sx * s_scale);
    sc.top = (LONG)(sy * s_scale);
    sc.right = (LONG)((sx + sw) * s_scale);
    sc.bottom = (LONG)((sy + sh) * s_scale);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
}

static void upload_and_draw(const Nv2aVertex *v, uint32_t count)
{
    const UINT stride = (UINT)sizeof(Nv2aVertex);
    const uint32_t cap = VB_BYTES / stride / 3 * 3;

    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    while (count >= 3) {
        uint32_t n = count < cap ? count : cap;
        size_t bytes = (size_t)n * stride;
        D3D11_MAPPED_SUBRESOURCE ms;
        D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
        UINT off;

        if (s_vb_pos + bytes > VB_BYTES) {
            mode = D3D11_MAP_WRITE_DISCARD;
            s_vb_pos = 0;
        }
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vb, 0, mode, 0, &ms)))
            return;
        memcpy((uint8_t *)ms.pData + s_vb_pos, v, bytes);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
        off = s_vb_pos;
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &off);
        ID3D11DeviceContext_Draw(s_ctx, n, 0);
        s_vb_pos += (uint32_t)bytes;
        v += n;
        count -= n;
    }
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    ID3D11ShaderResourceView *srv[8] = {0};
    ID3D11SamplerState *smp[4];
    D3D11_MAPPED_SUBRESOURCE ms;
    D3D11_BLEND_DESC bd;
    D3D11_DEPTH_STENCIL_DESC dd;
    DrawCB cb;
    Rt *rt;
    Zb *zb = NULL;
    float bf[4];
    int st, mode, cull = 0;

    if (!b->count || !ensure_device())
        return;
    if (!(rt = rt_get(s)))
        return;
    s_draw_seq++;
    if (rs->zeta_va)
        zb = zb_get(rs->zeta_va, rt->w * s_scale, rt->h * s_scale);

    memset(&cb, 0, sizeof cb);
    mode = b->combiner ? 2 : (b->texture ? 1 : 0);
    if (mode == 2) {
        const Nv2aCombiner *rc = b->combiner;
        uint32_t n = rc->control & 0xFF, fl = rc->control >> 8, i;
        if (n > 8)
            n = 8;
        for (i = 0; i < n; i++) {
            cb.rc[i][0] = rc->color_icw[i];
            cb.rc[i][1] = rc->alpha_icw[i];
            cb.rc[i][2] = rc->color_ocw[i];
            cb.rc[i][3] = rc->alpha_ocw[i];
            unpack(rc->factor0[(fl & 0x010) ? i : 0], cb.c0[i]);
            unpack(rc->factor1[(fl & 0x100) ? i : 0], cb.c1[i]);
        }
        cb.fin[0] = rc->final0;
        cb.fin[1] = rc->final1;
        cb.fin[2] = (rc->final0 || rc->final1) ? 1u : 0u;
        cb.fin[3] = n;
        cb.flags[0] = fl;
        cb.flags[1] = (rc->stage_program & 0x1F) ? 1u : 0u;
        cb.flags[2] = b->clip_plane_mode;
        cb.alpha[3] = rc->stage_program;
        unpack(rc->final_c0, cb.fc0);
        unpack(rc->final_c1, cb.fc1);
        unpack(b->fog_color, cb.fogc);
        for (st = 0; st < 4; st++)
            bind_stage(st, b->stages[st], rt, 0, srv, srv + 4, &smp[st], cb.st[st]);
    } else {
        for (st = 0; st < 4; st++)
            smp[st] = s_samp_linear;
        cb.st[0][0] = cb.st[0][1] = 1.0f;
        if (mode == 1) {
            bind_stage(0, b->texture, rt, 1, srv, srv + 4, &smp[0], cb.st[0]);
            if (!srv[0])
                mode = 0;          /* undecodable: diffuse, as the CPU path */
        }
    }
    cb.flags[3] = (uint32_t)mode;
    cb.vp[0] = 2.0f / (float)rt->w;
    cb.vp[1] = -2.0f / (float)rt->h;
    cb.vp[2] = s->zeta_format == 1 ? 1.0f / 65535.0f : 1.0f / 16777215.0f;
    cb.alpha[0] = rs->alpha_test_enable ? 1u : 0u;
    cb.alpha[1] = (rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207)
                ? rs->alpha_func - 0x200 : 7u;
    cb.alpha[2] = rs->alpha_ref & 0xFF;

    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &ms)))
        return;
    memcpy(ms.pData, &cb, sizeof cb);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb, 0);

    /* Blend. */
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].BlendEnable = rs->blend_enable ? TRUE : FALSE;
    bd.RenderTarget[0].SrcBlend = map_blend(rs->blend_src, 0, (int)rt->has_alpha);
    bd.RenderTarget[0].DestBlend = map_blend(rs->blend_dst, 0, (int)rt->has_alpha);
    bd.RenderTarget[0].BlendOp = map_blend_op(rs->blend_eq);
    bd.RenderTarget[0].SrcBlendAlpha = map_blend(rs->blend_src, 1, (int)rt->has_alpha);
    bd.RenderTarget[0].DestBlendAlpha = map_blend(rs->blend_dst, 1, (int)rt->has_alpha);
    bd.RenderTarget[0].BlendOpAlpha = bd.RenderTarget[0].BlendOp;
    bd.RenderTarget[0].RenderTargetWriteMask = map_write_mask(rs->color_mask);
    unpack(rs->blend_color, bf);
    if (rs->blend_src == 0x8003 || rs->blend_src == 0x8004
        || rs->blend_dst == 0x8003 || rs->blend_dst == 0x8004)
        bf[0] = bf[1] = bf[2] = bf[3];     /* constant alpha: D3D has one factor */

    /* Depth and stencil. The CPU path writes depth whenever writes are on,
     * test or no test; so does this. */
    memset(&dd, 0, sizeof dd);
    if (zb) {
        dd.DepthEnable = (rs->depth_test_enable || rs->depth_write) ? TRUE : FALSE;
        dd.DepthFunc = rs->depth_test_enable ? map_cmp(rs->depth_func) : D3D11_COMPARISON_ALWAYS;
        dd.DepthWriteMask = rs->depth_write ? D3D11_DEPTH_WRITE_MASK_ALL
                                            : D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.StencilEnable = rs->stencil_enable ? TRUE : FALSE;
        dd.StencilReadMask = (UINT8)rs->stencil_func_mask;
        dd.StencilWriteMask = (UINT8)rs->stencil_write_mask;
        dd.FrontFace.StencilFunc = map_cmp(rs->stencil_func);
        dd.FrontFace.StencilFailOp = map_sop(rs->stencil_fail);
        dd.FrontFace.StencilDepthFailOp = map_sop(rs->stencil_zfail);
        dd.FrontFace.StencilPassOp = map_sop(rs->stencil_zpass);
        dd.BackFace = dd.FrontFace;
    } else {
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dd.FrontFace.StencilFunc = dd.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    }

    /* Culling (RECOMP_GPU_CULL=0 turns it off). D3D judges winding on the
     * render target, whose rows run down like the surface's, and NV2A's GL
     * front-face enums read the same way: GL's CCW front (0x0901) is
     * counter-clockwise on screen, D3D's front face with
     * FrontCounterClockwise set. s_rs[1] culls CCW, s_rs[2] CW.
     * Checked against JSRF: its cel outlines are inflated copies of the
     * skaters that only their back faces may show; culled the other way
     * (xemu's y-up reading) the world vanishes, and not culled at all the
     * shell's front faces cover every skater in its dark outline colour.
     * Needs strips emitted with their hardware winding (nv2a_pb_exec.c
     * strip_alt_winding, on by default). */
    if (s_cull && rs->cull_enable) {
        int ccw_front = rs->front_face != 0x0900;          /* GL_CW 0x0900 */
        int cull_front = rs->cull_face == 0x0404;          /* GL_FRONT */
        if (rs->cull_face == 0x0408)                       /* FRONT_AND_BACK */
            return;
        cull = cull_front == ccw_front ? 1 : 2;
    }

    set_target(rt, zb, s->clip_x, s->clip_y, s->width, s->height);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs[cull]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(&bd), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(&dd),
                                               rs->stencil_ref & 0xFF);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, smp);
    upload_and_draw(b->vertices, b->count);
    rt->last_frame = s_frame;
}

static void misc_cb(const float clear[4], float u, float v)
{
    D3D11_MAPPED_SUBRESOURCE ms;
    MiscCB m;
    memset(&m, 0, sizeof m);
    if (clear)
        memcpy(m.clear, clear, sizeof m.clear);
    m.uvscale[0] = u;
    m.uvscale[1] = v;
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_misc, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, &m, sizeof m);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_misc, 0);
    }
}

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    Rt *rt;
    float c[4];

    if (!ensure_device() || !(rt = rt_get(s)))
        return;
    unpack(argb, c);
    if (flags & 0xF0) {
        uint32_t mask = (flags >> 4) & 0xF;   /* R G B A: D3D's write-mask bits */
        if (mask == 0xF && s->clip_x == 0 && s->clip_y == 0
            && s->width >= rt->w && s->height >= rt->h) {
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, c);
        } else {
            /* Part of the target, or some channels: a quad. */
            D3D11_BLEND_DESC bd;
            ID3D11ShaderResourceView *none[8] = {0};
            memset(&bd, 0, sizeof bd);
            bd.RenderTarget[0].RenderTargetWriteMask = (UINT8)mask;
            misc_cb(c, 0.0f, 0.0f);
            set_target(rt, NULL, s->clip_x, s->clip_y, s->width, s->height);
            ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0]);
            ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(&bd), NULL, 0xFFFFFFFFu);
            ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
            ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
            ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
                                                       D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_full, NULL, 0);
            ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_clear, NULL, 0);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_cb_misc);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, none);
            ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        }
    }
    if ((flags & 0x3) && rs->zeta_va) {
        Zb *zb = zb_get(rs->zeta_va, rt->w * s_scale, rt->h * s_scale);
        if (zb) {
            UINT cf = ((flags & 1) ? D3D11_CLEAR_DEPTH : 0)
                    | ((flags & 2) ? D3D11_CLEAR_STENCIL : 0);
            float depth = s->zeta_format == 1 ? (float)(zstencil & 0xFFFF) / 65535.0f
                                              : (float)(zstencil >> 8) / 16777215.0f;
            ID3D11DeviceContext_ClearDepthStencilView(s_ctx, zb->dsv, cf, depth,
                                                      (UINT8)(zstencil & 0xFF));
        }
    }
    rt->last_frame = s_frame;
}

/* ── Presentation ──────────────────────────────────────────────────────── */

static int make_back_rtv(void)
{
    ID3D11Texture2D *back = NULL;
    HRESULT hr = IDXGISwapChain1_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&back);
    if (FAILED(hr))
        return 0;
    hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)back, NULL, &s_back_rtv);
    ID3D11Texture2D_Release(back);
    return SUCCEEDED(hr);
}

static void client_size(uint32_t *w, uint32_t *h)
{
    RECT r;
    GetClientRect(s_hwnd, &r);
    *w = r.right > r.left ? (uint32_t)(r.right - r.left) : 1;
    *h = r.bottom > r.top ? (uint32_t)(r.bottom - r.top) : 1;
}

static int ensure_chain(void)
{
    IDXGIDevice *dd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory2 *fac = NULL;
    DXGI_SWAP_CHAIN_DESC1 d;
    HRESULT hr;
    static int failed;

    if (s_chain)
        return 1;
    if (failed || !(s_hwnd = (HWND)xbox_FramebufferWindowHandle()))
        return 0;
    if (FAILED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
        || FAILED(IDXGIDevice_GetAdapter(dd, &ad))
        || FAILED(IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac))) {
        if (dd) IDXGIDevice_Release(dd);
        if (ad) IDXGIAdapter_Release(ad);
        failed = 1;
        return 0;
    }
    if (!s_vsync) {
        IDXGIFactory5 *f5 = NULL;
        BOOL tear = FALSE;
        if (SUCCEEDED(IDXGIFactory2_QueryInterface(fac, &IID_IDXGIFactory5,
                                                   (void **)&f5))) {
            if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5,
                           DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof tear)))
                tear = FALSE;
            IDXGIFactory5_Release(f5);
        }
        s_tear_flags = tear ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    }
    client_size(&s_bw, &s_bh);
    memset(&d, 0, sizeof d);
    d.Width = s_bw;
    d.Height = s_bh;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.Flags = s_tear_flags;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(fac, (IUnknown *)s_dev, s_hwnd, &d,
                                              NULL, NULL, &s_chain);
    if (SUCCEEDED(hr))
        IDXGIFactory2_MakeWindowAssociation(fac, s_hwnd, DXGI_MWA_NO_ALT_ENTER);
    IDXGIFactory2_Release(fac);
    IDXGIAdapter_Release(ad);
    IDXGIDevice_Release(dd);
    if (FAILED(hr) || !make_back_rtv()) {
        d3d_log("swap chain", hr);
        if (s_chain) { IDXGISwapChain1_Release(s_chain); s_chain = NULL; }
        failed = 1;
        return 0;
    }
    fprintf(stderr, "  [GPU-D3D11] presenting into the framebuffer window (%ux%u)\n",
            s_bw, s_bh);
    return 1;
}

static void present(void)
{
    static const float black[4] = {0, 0, 0, 1};
    ID3D11ShaderResourceView *none[8] = {0};
    uint32_t va, pitch, cw, ch;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    float lw, lh, k;
    Rt *rt;

    if (!ensure_chain())
        return;
    client_size(&cw, &ch);
    if (cw != s_bw || ch != s_bh) {
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        ID3D11RenderTargetView_Release(s_back_rtv);
        s_back_rtv = NULL;
        if (FAILED(IDXGISwapChain1_ResizeBuffers(s_chain, 0, cw, ch, DXGI_FORMAT_UNKNOWN,
                                                 s_tear_flags))
            || !make_back_rtv())
            return;
        s_bw = cw;
        s_bh = ch;
    }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_back_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
    if (nv2a_backend_presented(&va, &pitch) && (rt = rt_find(va)) && rt->region_w) {
        /* The frame's logical shape (the anti-aliased surface is 2x in each
         * scaled direction), fitted and centred. */
        lw = (float)rt->region_w / (float)rt->aa_sx;
        lh = (float)rt->region_h / (float)rt->aa_sy;
        k = (float)s_bw / lw < (float)s_bh / lh ? (float)s_bw / lw : (float)s_bh / lh;
        vp.Width = lw * k;
        vp.Height = lh * k;
        vp.TopLeftX = ((float)s_bw - vp.Width) * 0.5f;
        vp.TopLeftY = ((float)s_bh - vp.Height) * 0.5f;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        sc.left = 0; sc.top = 0; sc.right = (LONG)s_bw; sc.bottom = (LONG)s_bh;
        misc_cb(NULL, (float)rt->region_w / (float)rt->w, (float)rt->region_h / (float)rt->h);
        ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
        ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
        ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0]);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_opaque, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
        ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_full, NULL, 0);
        ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_present, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_cb_misc);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &rt->srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_samp_linear);
        ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, none);
    }
    IDXGISwapChain1_Present(s_chain, s_vsync ? 1u : 0u,
                            s_tear_flags ? DXGI_PRESENT_ALLOW_TEARING : 0u);
}

/* Copies the presented surface back into guest memory, for the executor's
 * frame dumps and anything else that reads the framebuffer there. */
static void be_present_sync(void)
{
    static ID3D11Texture2D *staging;
    static uint32_t sw, shh;
    static int wanted = -1;
    D3D11_MAPPED_SUBRESOURCE ms;
    uint32_t va, pitch, x, y;
    uint8_t *mem;
    Rt *rt;

    if (wanted < 0)
        wanted = getenv("RECOMP_GPU_READBACK") || getenv("RECOMP_FB_DUMP_FLIPS")
              || getenv("RECOMP_FB_DUMP");
    if (!wanted || !s_dev || !nv2a_backend_presented(&va, &pitch)
        || !(rt = rt_find(va)) || rt->swizzled || !pitch)
        return;
    if (!staging || sw != rt->w * s_scale || shh != rt->h * s_scale) {
        D3D11_TEXTURE2D_DESC td;
        if (staging)
            ID3D11Texture2D_Release(staging);
        staging = NULL;
        memset(&td, 0, sizeof td);
        td.Width = rt->w * s_scale; td.Height = rt->h * s_scale;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &staging)))
            return;
        sw = td.Width;
        shh = td.Height;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)staging, (ID3D11Resource *)rt->tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &ms)))
        return;
    mem = (uint8_t *)xbox_GetMemoryOffset() + va;
    for (y = 0; y < rt->region_h; y++) {
        const uint32_t *src = (const uint32_t *)((const uint8_t *)ms.pData
                                                 + (size_t)y * s_scale * ms.RowPitch);
        uint8_t *dst = mem + (size_t)y * pitch;
        if (rt->bpp == 4) {
            if (s_scale == 1)
                memcpy(dst, src, (size_t)rt->region_w * 4);
            else
                for (x = 0; x < rt->region_w; x++)
                    ((uint32_t *)dst)[x] = src[x * s_scale];
        } else if (rt->bpp == 2) {
            for (x = 0; x < rt->region_w; x++) {
                uint32_t p = src[x * s_scale];
                ((uint16_t *)dst)[x] = (uint16_t)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0)
                                                | ((p >> 3) & 0x001F));
            }
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)staging, 0);
    rt->mem_hash = rt_mem_hash(rt);
}

static void be_flip(void)
{
    int i;

    if (!s_dev)
        return;
    present();
    s_frame++;
    if ((s_frame % 120) == 0) {
        if (s_tex_nfree >= 0)
            tex_sweep(600);
        for (i = 0; i < MAX_RT; i++)
            if (s_rts[i].tex && s_frame - s_rts[i].last_frame > 600)
                rt_release(&s_rts[i]);
        for (i = 0; i < MAX_ZB; i++)
            if (s_zbs[i].tex && s_frame - s_zbs[i].last_frame > 600) {
                ID3D11DepthStencilView_Release(s_zbs[i].dsv);
                ID3D11Texture2D_Release(s_zbs[i].tex);
                memset(&s_zbs[i], 0, sizeof s_zbs[i]);
            }
    }
}

static const Nv2aBackend s_backend = { be_clear, be_draw, be_flip };

int nv2a_d3d11_install(void)
{
    const char *e = getenv("RECOMP_GPU");

    if (!e || _stricmp(e, "d3d11") != 0)
        return 0;
    if ((e = getenv("RECOMP_GPU_SCALE")) != NULL) {
        int v = atoi(e);
        s_scale = v < 1 ? 1u : v > 8 ? 8u : (uint32_t)v;
    }
    if ((e = getenv("RECOMP_GPU_FILTER")) != NULL)
        s_filter_override = (e[0] == 'p' || e[0] == 'P') ? 1 : (e[0] == 'a' || e[0] == 'A') ? 2 : 0;
    s_cull = !((e = getenv("RECOMP_GPU_CULL")) != NULL && e[0] == '0');
    s_vsync = (e = getenv("RECOMP_PRESENT_VSYNC")) != NULL && e[0] == '1';
    xbox_FramebufferWindowSetExternalPresent(1);
    nv2a_backend_register_with_present_sync(&s_backend, be_present_sync);
    fprintf(stderr, "  [GPU-D3D11] NV2A back end registered (scale %ux)\n", s_scale);
    return 1;
}

#endif /* _WIN32 */
