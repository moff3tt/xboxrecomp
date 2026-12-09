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
 *     Each combiner setup also gets that shader specialised to it, compiled
 *     in the background (ps_for); the uber shader draws until it is ready.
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
 *                           (aniso: every texture, 2D art included)
 *   RECOMP_GPU_ANISO=<n>    anisotropic filtering for textures the title
 *                           mipmaps with a linear minify, 0 or 2-16
 *                           (default 16; 0 keeps the title's filter)
 *   RECOMP_GPU_SPRITE_CLAMP=0  let 2D sprites sample past their edges when
 *                           scaled (faint lines along menu art; s_hlsl gs)
 *   RECOMP_GPU_CULL=0       ignore the title's face culling (the CPU path
 *                           never culls; on by default here)
 *   RECOMP_GPU_READBACK=1   copy every presented frame back to guest memory
 *                           (on by itself when RECOMP_FB_DUMP[_FLIPS] is set,
 *                           so frame dumps keep working)
 *   RECOMP_GPU_UBERSHADER=1 no specialised pixel shaders (see ps_for for
 *                           RECOMP_GPU_SHADER_SYNC/_CACHE/_LOG/_CHECK)
 *   RECOMP_GPU_VSH=0        transform vertices on the CPU (see vsh_init for
 *                           RECOMP_GPU_VSH_CHECK/_LOG)
 *   RECOMP_GPU_DEBUG=1      D3D11 debug layer
 *   RECOMP_PRESENT_VSYNC=1  wait for vblank in Present (default off: the
 *                           executor's flip hold already paces the title)
 *
 * ponytail: the PVIDEO overlay (fb_present.c fb_overlay) is not composited;
 * mip levels are generated on the GPU rather than read from the title's
 * chain; dot-product stage modes read zero, as on the CPU path (which also
 * reads zero for bump-env, drawn here);
 * swizzled surfaces are not read back; partial depth clears clear the whole
 * depth buffer.
 */
#include "nv2a_d3d11.h"

#if !defined(_WIN32)
int nv2a_d3d11_install(void) { return 0; }
void nv2a_d3d11_hor_plus_frame(int on) { (void)on; }
#else

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel/nv2a_backend.h"
#include "nv2a_vsh_hlsl.h"
#include "tex_pack.h"
#include "smaa/AreaTex.h"       /* SMAA's lookup textures (MIT, see smaa/) */
#include "smaa/SearchTex.h"
#include "smaa_hlsl.h"          /* s_smaa_hlsl: smaa/SMAA.hlsl, embedded */

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void  xbox_FramebufferWindowSetExternalPresent(int on);
extern void *xbox_FramebufferWindowHandle(void);
extern void  xbox_DisplayOutputSize(uint32_t *w, uint32_t *h);
extern int   xbox_FramebufferWindowTakeReplayRequest(void);

/* ── HLSL ──────────────────────────────────────────────────────────────── */

static const char s_hlsl[] =
"cbuffer Draw : register(b0) {\n"
"  float4 g_vp;      /* 2/w, -2/h, 2^-bits, zmax (depth: see zb_get) */\n"
"  uint4  g_alpha;   /* test enable, func 0-7, ref, stage modes */\n"
"  uint4  g_rc[8];   /* colour icw, alpha icw, colour ocw, alpha ocw */\n"
"  float4 g_c0[8];\n"
"  float4 g_c1[8];\n"
"  uint4  g_fin;     /* final0, final1, has final, stage count */\n"
"  uint4  g_flags;   /* control>>8, r0.a from t0, clip-plane mode, mode */\n"
"  float4 g_fc0, g_fc1, g_fogc;\n"
"  float4 g_st[4];   /* uv scale, has texture, cube */\n"
"  uint4  g_ext;     /* w-buffer, sprite-clamp stage mask (gs) */\n"
"  float4 g_tsz[4];  /* texel grid sprites are clamped to (box_clamp) */\n"
"  float4 g_ws;      /* Hor+ widescreen: x scale, centre (ndc): hor_plus; zw: screen offset (ndc) */\n"
"  float4 g_bm[4];   /* bump env matrix m00 m01 m10 m11 (stage modes 6, 7) */\n"
"  float4 g_bl[4];   /* bump env luminance scale, offset (mode 7) */\n"
"};\n"
"cbuffer Misc : register(b1) { float4 g_clear; float4 g_uvscale; };\n"
"Texture2D T0 : register(t0); Texture2D T1 : register(t1);\n"
"Texture2D T2 : register(t2); Texture2D T3 : register(t3);\n"
"TextureCube C0 : register(t4); TextureCube C1 : register(t5);\n"
"TextureCube C2 : register(t6); TextureCube C3 : register(t7);\n"
"SamplerState S0 : register(s0); SamplerState S1 : register(s1);\n"
"SamplerState S2 : register(s2); SamplerState S3 : register(s3);\n"
/* What the pixel shader branches on. The uber shader reads it from the
 * constant buffer; a specialised variant (ps_for) is this same source
 * behind a header that defines SPEC and binds every K_ to a literal, so the
 * compiler folds the branches away and R[] lives in registers. */
"#ifndef SPEC\n"
"#define K_MODE   g_flags.w\n"
"#define K_FIN0   g_fin.x\n"
"#define K_FIN1   g_fin.y\n"
"#define K_HASFIN g_fin.z\n"
"#define K_MUX    (g_flags.x & 1)\n"
"#define K_T0A    g_flags.y\n"
"#define K_CLIP   g_flags.z\n"
"#define K_PROG   g_alpha.w\n"
"#define K_ATEST  g_alpha.x\n"
"#define K_AFUNC  g_alpha.y\n"
"#define K_TEX(st)  (g_st[st].z > 0)\n"
"#define K_CUBE(st) (g_st[st].w > 0)\n"
"#define RC_STAGES [loop] for (uint s = 0; s < g_fin.w; s++) rc_stage(g_rc[s], g_c0[s], g_c1[s]);\n"
"#define K_WBUF   0\n"
"#endif\n"
"struct VI { float4 pos : POSITION; float4 diff : DIFFUSE; float2 uv : UV;\n"
"  float4 d0 : D0; float4 d1 : D1; float4 t0 : TC0; float4 t1 : TC1;\n"
"  float4 t2 : TC2; float4 t3 : TC3; float fog : FOG; };\n"
"struct PI { float4 p : SV_Position; float4 c0 : COLOR0; float4 c1 : COLOR1;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2;\n"
"  float4 t3 : TEXCOORD3; float fog : TEXCOORD4; float wz : TEXCOORD5;\n"
"  nointerpolation float4 b0 : BOX0; nointerpolation float4 b1 : BOX1;\n"
"  nointerpolation float4 b2 : BOX2; nointerpolation float4 b3 : BOX3;\n"
"#ifdef GS_CD\n"
"  float2 cd : SV_ClipDistance0;\n"
"#endif\n"
"};\n"
"#define NO_BOX float4(1e30, 1e30, -1e30, -1e30)\n"
"PI vs(VI i) {\n"
"  PI o;\n"
"  o.b0 = NO_BOX; o.b1 = NO_BOX; o.b2 = NO_BOX; o.b3 = NO_BOX;\n"
"  float rhw = i.pos.w;\n"
"  float w = (rhw > 0.0 && rhw < 1e30) ? 1.0 / rhw : 1.0;\n"
"  float2 ndc = i.pos.xy * g_vp.xy + float2(-1.0, 1.0) + g_ws.zw;\n"
"  ndc.x = (ndc.x - g_ws.y) * g_ws.x + g_ws.y;\n"
"  float z = saturate((g_vp.w - i.pos.z) * g_vp.z);\n"
"  o.p = float4(ndc * w, z * w, w);\n"
"  o.wz = w;\n"
"  if (g_flags.w == 2) {\n"
"    o.c0 = i.d0; o.c1 = i.d1; o.t0 = i.t0; o.t1 = i.t1; o.t2 = i.t2; o.t3 = i.t3;\n"
"    o.fog = i.fog;\n"
"  } else {\n"
"    o.c0 = i.diff; o.c1 = 0; o.t0 = float4(i.uv, 0, 1); o.t1 = 0; o.t2 = 0; o.t3 = 0;\n"
"    o.fog = 1;\n"
"  }\n"
"  return o;\n"
"}\n"
/* Sprites (bind_stage's `edge_clamp`). A triangle drawn flat to the screen
 * whose coordinates for a stage are aligned with it -- u the same along
 * its vertical edges, v along its horizontal ones, as for either half of a
 * 2D quad -- gets that stage's coordinate box, and the pixel shader keeps
 * samples half a texel inside it. At the native resolution every pixel of
 * a 1:1 sprite samples a texel centre; scaled up, the pixels along its
 * edges sample between its last texel and the one beyond (the wrapped
 * opposite edge, a neighbour in an atlas), which showed as faint lines
 * along the edges of JSRF's menu art and title text. */
"float2 st_uv(float4 c, uint st, uint mode) {\n"
"  float q = c.w != 0.0 ? c.w : 1.0;\n"
"  return (mode == 3 ? c.xy : c.xy / q) * g_st[st].xy;\n"
"}\n"
"float4 sprite_box(float2 p[3], float2 uv[3]) {\n"
"  float2 lo = min(min(p[0], p[1]), p[2]), hi = max(max(p[0], p[1]), p[2]);\n"
"  float2 eps = max(hi - lo, 1e-6) * 1e-3;\n"
"  float2 ulo = min(min(uv[0], uv[1]), uv[2]), uhi = max(max(uv[0], uv[1]), uv[2]);\n"
"  float2 ueps = max(uhi - ulo, 1e-6) * 1e-3;\n"
"  bool hor = false, ver = false, ok = true;\n"
"  [unroll] for (uint e = 0; e < 3; e++) {\n"
"    uint a = e, b = (e + 1) % 3;\n"
"    float2 dp = abs(p[a] - p[b]), du = abs(uv[a] - uv[b]);\n"
"    if (dp.x < eps.x) { ver = true; ok = ok && du.x < ueps.x; }\n"
"    if (dp.y < eps.y) { hor = true; ok = ok && du.y < ueps.y; }\n"
"  }\n"
"  return (ok && hor && ver) ? float4(ulo, uhi) : NO_BOX;\n"
"}\n"
"[maxvertexcount(3)]\n"
"void gs(triangle PI i[3], inout TriangleStream<PI> s) {\n"
"  float4 bx[4] = { NO_BOX, NO_BOX, NO_BOX, NO_BOX };\n"
"  float w = i[0].p.w;\n"
"  if (abs(i[1].p.w - w) <= abs(w) * 1e-5 && abs(i[2].p.w - w) <= abs(w) * 1e-5) {\n"
"    float2 p[3] = { i[0].p.xy / w, i[1].p.xy / w, i[2].p.xy / w };\n"
"    [unroll] for (uint st = 0; st < 4; st++) {\n"
"      if (!((g_ext.y >> st) & 1)) continue;\n"
"      uint mode = g_flags.w == 2 ? (g_alpha.w >> (st * 5)) & 31 : 1;\n"
"      float4 c0 = st == 0 ? i[0].t0 : st == 1 ? i[0].t1 : st == 2 ? i[0].t2 : i[0].t3;\n"
"      float4 c1 = st == 0 ? i[1].t0 : st == 1 ? i[1].t1 : st == 2 ? i[1].t2 : i[1].t3;\n"
"      float4 c2 = st == 0 ? i[2].t0 : st == 1 ? i[2].t1 : st == 2 ? i[2].t2 : i[2].t3;\n"
"      float2 uv[3] = { st_uv(c0, st, mode), st_uv(c1, st, mode), st_uv(c2, st, mode) };\n"
"      if (mode >= 1 && mode <= 3) bx[st] = sprite_box(p, uv);\n"
"    }\n"
"  }\n"
"  [unroll] for (uint k = 0; k < 3; k++) {\n"
"    PI o = i[k];\n"
"    o.b0 = bx[0]; o.b1 = bx[1]; o.b2 = bx[2]; o.b3 = bx[3];\n"
"    s.Append(o);\n"
"  }\n"
"}\n"
"float2 box_clamp(float2 uv, float4 bx, float2 dim) {\n"
"  if (bx.x > bx.z) return uv;\n"
"  float2 h = 0.5 / dim, mid = (bx.xy + bx.zw) * 0.5;\n"
"  return clamp(uv, min(bx.xy + h, mid), max(bx.zw - h, mid));\n"
"}\n"
"float4 samp(uint st, float2 uv, float2 gx, float2 gy) {\n"
"  float4 r;\n"
"  if (st == 0) r = T0.SampleGrad(S0, uv, gx, gy);\n"
"  else if (st == 1) r = T1.SampleGrad(S1, uv, gx, gy);\n"
"  else if (st == 2) r = T2.SampleGrad(S2, uv, gx, gy);\n"
"  else r = T3.SampleGrad(S3, uv, gx, gy);\n"
"  if (g_tsz[st].z > 0) r.a = 1.0;\n"   /* render target read without alpha */
"  return r;\n"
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
"void rc_stage(uint4 w, float4 c0, float4 c1) {\n"
"    uint fl = w.z >> 12, afl = w.w >> 12;\n"
"    R[1] = c0; R[2] = c1;\n"
"    bool mux = K_MUX ? R[12].a >= 0.5 : (((int)(R[12].a * 255.0)) & 1) != 0;\n"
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
"}\n"
"float4 combine(float4 v0, float4 v1, float fog, float4 t[4]) {\n"
"  [unroll] for (uint k = 0; k < 16; k++) R[k] = 0;\n"
"  R[3] = float4(g_fogc.rgb, fog); R[4] = v0; R[5] = v1;\n"
"  R[8] = t[0]; R[9] = t[1]; R[10] = t[2]; R[11] = t[3];\n"
"  R[12].a = K_T0A ? t[0].a : 1.0;\n"
"  RC_STAGES\n"
"  float4 r;\n"
"  if (K_HASFIN) {\n"
"    uint f0 = K_FIN0, f1 = K_FIN1, ff = f1 & 255;\n"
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
"float4 ps_color(PI i) {\n"
"  float4 o;\n"
"  if (K_MODE == 2) {\n"
"    float4 tc[4] = { i.t0, i.t1, i.t2, i.t3 };\n"
"    float4 bx[4] = { i.b0, i.b1, i.b2, i.b3 };\n"
"    float4 t[4];\n"
"    bool kill = false;\n"
"    [unroll] for (uint st = 0; st < 4; st++) {\n"
"      uint mode = (K_PROG >> (st * 5)) & 31;\n"
"      float4 c = tc[st];\n"
"      float q = c.w != 0.0 ? c.w : 1.0;\n"
"      float2 uv = mode == 3 ? c.xy : c.xy / q;\n"
     /* BUMPENVMAP (6, 7): the previous stage's texel is a signed (du, dv)
      * in its blue and green bytes -- NV2A's V8U8/X8L8V8U8 are the same
      * bytes as G8B8/X8R8G8B8, read as two's complement -- turned by the
      * stage's matrix into an offset in this stage's coordinates. */
"      if ((mode == 6 || mode == 7) && st > 0) {\n"
"        float2 b8 = round(t[st - 1].bg * 255.0);\n"
"        float2 d = (b8 >= 128.0 ? b8 - 256.0 : b8) / 127.0;\n"
"        uv += float2(dot(g_bm[st].xz, d), dot(g_bm[st].yw, d));\n"
"      }\n"
"      uv *= g_st[st].xy;\n"
"      float2 gx = ddx(uv), gy = ddy(uv);\n"
"      float3 dgx = ddx(c.xyz), dgy = ddy(c.xyz);\n"
"      if (bx[st].x <= bx[st].z) uv = box_clamp(uv, bx[st], g_tsz[st].xy);\n"
"      float4 r = 0;\n"
"      if (mode == 0) r = float4(0, 0, 0, 1);\n"
"      else if (mode == 1 || mode == 2 || mode == 3) {\n"
"        if (mode == 3 && K_CUBE(st)) r = sampc(st, c.xyz, dgx, dgy);\n"
"        else r = K_TEX(st) ? samp(st, uv, gx, gy) : 1.0;\n"
"      } else if ((mode == 6 || mode == 7) && st > 0) {\n"
"        r = K_TEX(st) ? samp(st, uv, gx, gy) : 1.0;\n"
"        if (mode == 7) r *= g_bl[st].x * t[st - 1].r + g_bl[st].y;\n"
"      } else if (mode == 4) r = saturate(c);\n"
"      else if (mode == 5) {\n"
"        [unroll] for (uint j = 0; j < 4; j++) {\n"
"          bool ge = ((K_CLIP >> (st * 4 + j)) & 1) != 0;\n"
"          if (ge ? c[j] >= 0.0 : c[j] < 0.0) kill = true;\n"
"        }\n"
"      }\n"
"      t[st] = r;\n"
"    }\n"
"    if (kill) discard;\n"
"    o = combine(i.c0, i.c1, i.fog, t);\n"
"  } else if (K_MODE == 1) {\n"
"    float4 t0 = T0.Sample(S0, box_clamp(i.t0.xy * g_st[0].xy, i.b0, g_tsz[0].xy));\n"
"    if (g_tsz[0].z > 0) t0.a = 1.0;\n"
"    o = i.c0 * t0;\n"
"  } else {\n"
"    o = i.c0;\n"
"  }\n"
"  if (K_ATEST) {\n"
"    int v = (int)(o.a * 255.0 + 0.5), r = (int)g_alpha.z; uint f = K_AFUNC; bool ok;\n"
"    if (f == 0) ok = false; else if (f == 1) ok = v < r; else if (f == 2) ok = v == r;\n"
"    else if (f == 3) ok = v <= r; else if (f == 4) ok = v > r; else if (f == 5) ok = v != r;\n"
"    else if (f == 6) ok = v >= r; else ok = true;\n"
"    if (!ok) discard;\n"
"  }\n"
"  return o;\n"
"}\n"
/* The w-buffer (Nv2aRenderState.w_buffer): the depth is the eye-space w at
 * the pixel -- wz, w interpolated perspective-correct -- in depth-buffer
 * units, whole units as the NV2A stores them (xemu psh.c); w <= 0 (behind
 * the eye) or NaN is the far end. Only a specialised variant writes it, so
 * every other draw keeps early depth testing; the uber shader, which draws
 * only until a variant is built, does not. */
"#if K_WBUF\n"
"float4 ps(PI i, out float dep : SV_Depth) : SV_Target {\n"
"  float w = i.wz;\n"
"  dep = w > 0.0 ? max((g_vp.w - floor(w)) * g_vp.z, 0.0) : 0.0;\n"
"  return ps_color(i);\n"
"}\n"
"#else\n"
"float4 ps(PI i) : SV_Target { return ps_color(i); }\n"
"#endif\n"
"struct FI { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
"FI vs_full(uint id : SV_VertexID) {\n"
"  FI o; float2 q = float2((id << 1) & 2, id & 2);\n"
"  o.uv = q; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o;\n"
"}\n"
"float4 ps_clear(FI i) : SV_Target { return g_clear; }\n"
"float4 ps_present(FI i) : SV_Target { return float4(T0.Sample(S0, i.uv * g_uvscale.xy).rgb, 1); }\n";

/* Full-screen passes on a finished image, kept apart from s_hlsl so they
 * don't change the hash the cached combiner shaders are filed under. They
 * run behind s_hlsl's vs_full. */
static const char s_hlsl_post[] =
"cbuffer Misc : register(b1) { float4 g_a; float4 g_b; };\n"
"Texture2D Src : register(t0);\n"
"SamplerState Lin : register(s0);\n"
"struct FI { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
/* Pixel for pixel. */
"float4 ps_blit(FI i) : SV_Target { return Src.Load(int3(i.p.xy, 0)); }\n"
/* Edge smoothing, at the internal resolution, 1:1 over Src. g_a.xy: 1/size,
 * g_a.zw: size - 1; g_b.xy: contrast thresholds (absolute, relative).
 * Where the 3x3 neighbourhood has contrast, the Sobel gradient gives the
 * edge's direction and the pixel is averaged with points along the edge
 * only: a staircase's steps blend into a slope, and nothing blurs across
 * the edge. The wider pair is kept only if it stays inside the local luma
 * range, so thin features are not smeared out. How much is blended goes
 * with how clean the edge is: a straight step of contrast d gives a Sobel
 * response of 4d, texture detail of the same contrast much less (its
 * gradients cancel), and detail is left alone. */
"float lum(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
"float3 tap(float2 uv) { return Src.SampleLevel(Lin, uv, 0).rgb; }\n"
"float4 ps_edge(FI i) : SV_Target {\n"
"  int2 q = int2(i.p.xy);\n"
"  float3 c = Src.Load(int3(q, 0)).rgb;\n"
"  float l[9];\n"
"  [unroll] for (int y = 0; y < 3; y++)\n"
"    [unroll] for (int x = 0; x < 3; x++)\n"
"      l[y * 3 + x] = lum(Src.Load(int3(clamp(q + int2(x - 1, y - 1), 0, int2(g_a.zw)), 0)).rgb);\n"
"  float lo = min(l[4], min(min(l[1], l[7]), min(l[3], l[5])));\n"
"  float hi = max(l[4], max(max(l[1], l[7]), max(l[3], l[5])));\n"
"  if (hi - lo < max(g_b.x, hi * g_b.y)) return float4(c, 1);\n"
"  float gx = (l[0] + 2.0 * l[3] + l[6]) - (l[2] + 2.0 * l[5] + l[8]);\n"
"  float gy = (l[0] + 2.0 * l[1] + l[2]) - (l[6] + 2.0 * l[7] + l[8]);\n"
"  float2 t = float2(-gy, gx);\n"
"  float m = length(t);\n"
"  float k = saturate((m / (4.0 * (hi - lo)) - 0.35) * 2.0);\n"
"  if (k <= 0.0) return float4(c, 1);\n"
"  t *= g_a.xy / m;\n"
"  float2 uv = i.p.xy * g_a.xy;\n"
"  float3 n = 0.5 * (tap(uv + 0.5 * t) + tap(uv - 0.5 * t));\n"
"  float3 f = 0.5 * (n + 0.5 * (tap(uv + 1.5 * t) + tap(uv - 1.5 * t)));\n"
"  float lf = lum(f);\n"
"  return float4(lerp(c, lf < lo || lf > hi ? n : f, k), 1);\n"
"}\n"
/* The image onto the window. g_a.xy: uv scale (the region's share of the
 * texture), g_b.xy: source pixels per window pixel, g_b.zw: 1/texture size.
 * Shrinking, a grid of bilinear taps covers each window pixel's footprint
 * (a box filter); one tap would skip source pixels past 2:1. */
"float4 ps_down(FI i) : SV_Target {\n"
"  float2 uv = i.uv * g_a.xy;\n"
"  int2 n = clamp(int2(ceil(g_b.xy - 0.01)), 1, 6);\n"
"  float2 st = g_b.xy * g_b.zw / float2(n);\n"
"  float2 o = uv - st * (float2(n) - 1.0) * 0.5;\n"
"  float3 s = 0;\n"
"  for (int y = 0; y < n.y; y++)\n"
"    for (int x = 0; x < n.x; x++)\n"
"      s += Src.SampleLevel(Lin, o + st * float2(x, y), 0).rgb;\n"
"  return float4(s / (float)(n.x * n.y), 1);\n"
"}\n";

/* The output pass (RECOMP_GPU_SHARPEN, RECOMP_GPU_CRT, RECOMP_GPU_HDR):
 * from the image already scaled to the window (Src, the size of the
 * picture's rectangle) onto the back buffer. Runs only when one of the
 * three is on; otherwise ps_down draws straight to the back buffer.
 *   f_src: 1/size, size of Src
 *   f_fx:  sharpening 0-1, CRT (0 off, 1 flat, 2 curved), the title's
 *          lines and columns (480 and 640, or 853 with Hor+)
 *   f_crt: mask strength, scanline strength, glow, curvature
 *   f_hdr: on, paper white / 80 nits, peak / 80 nits, mask compensation
 * Light is worked in linear (gamma 2.2: what the art was made for). */
static const char s_hlsl_final[] =
"cbuffer Final : register(b2) { float4 f_src; float4 f_fx; float4 f_crt; float4 f_hdr; };\n"
"Texture2D Src : register(t0);\n"
"SamplerState Lin : register(s0);\n"
"struct FI { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
"float3 tolin(float3 c) { return pow(max(c, 0.0), 2.2); }\n"
"float3 at(float2 uv) { return Src.SampleLevel(Lin, uv, 0).rgb; }\n"
/* Contrast-adaptive sharpening, after AMD FidelityFX CAS (MIT; written
 * from its published description, not its code): the cross of neighbours
 * is subtracted with a weight that falls where the local range already
 * nears black or white, so edges sharpen without ringing or clipping. */
"float3 sharpen(float2 uv) {\n"
"  float3 c = at(uv);\n"
"  if (f_fx.x <= 0.0) return c;\n"
"  float3 n = at(uv - float2(0, f_src.y)), s = at(uv + float2(0, f_src.y));\n"
"  float3 w = at(uv - float2(f_src.x, 0)), e = at(uv + float2(f_src.x, 0));\n"
"  float3 mn = min(c, min(min(n, s), min(w, e)));\n"
"  float3 mx = max(c, max(max(n, s), max(w, e)));\n"
"  float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4)));\n"
"  float3 k = amp * (-1.0 / lerp(8.0, 5.0, f_fx.x));\n"
"  return saturate((c + (n + s + w + e) * k) / (1.0 + 4.0 * k));\n"
"}\n"
/* One scanline's colour at x: a little of the neighbouring columns, as a
 * TV's limited bandwidth softened them. */
"float3 line_at(float x, float l) {\n"
"  float2 uv = float2(x, (l + 0.5) / f_fx.z);\n"
"  float dx = 0.5 / f_fx.w;\n"
"  return tolin(0.5 * at(uv) + 0.25 * (at(uv - float2(dx, 0)) + at(uv + float2(dx, 0))));\n"
"}\n"
/* A CRT: each of the title's lines is a beam whose height grows with its
 * brightness (bright lines bloom into the gap, dark ones stay thin), seen
 * through an aperture grille (RGB stripes, one output pixel each), with
 * some glow. The beams are moved half an output pixel so a pixel row sits
 * on each beam's centre: at 2 rows a line, rows a quarter line off centre
 * would all come out alike and show no lines at all. */
"float3 crt(float2 uv, float2 px) {\n"
"  float y = uv.y * f_fx.z - 0.5 - 0.5 * f_fx.z * f_src.y;\n"
"  float l = floor(y), f = y - l;\n"
"  float3 a = line_at(uv.x, l), b = line_at(uv.x, l + 1.0);\n"
"  float3 sa = lerp(0.26, 0.42, sqrt(saturate(a)));\n"
"  float3 sb = lerp(0.26, 0.42, sqrt(saturate(b)));\n"
"  float3 beam = 1.3 * (a * exp(-0.5 * f * f / (sa * sa))\n"
"                     + b * exp(-0.5 * (1.0 - f) * (1.0 - f) / (sb * sb)));\n"
"  float3 c = lerp(lerp(a, b, f), beam, f_crt.y);\n"
"  int ph = (int)fmod(px.x, 3.0);\n"
"  float d = 1.0 - f_crt.x;\n"
"  float3 m = ph == 0 ? float3(1, d, d) : ph == 1 ? float3(d, 1, d) : float3(d, d, 1);\n"
"  c *= m * f_hdr.w;\n"
"  float2 g = float2(1.5 / f_fx.w, 1.5 / f_fx.z);\n"
"  float3 glow = tolin(0.25 * (at(uv + g) + at(uv - g) + at(uv + float2(g.x, -g.y))\n"
"                              + at(uv + float2(-g.x, g.y))));\n"
"  return c + f_crt.z * glow;\n"
"}\n"
"float4 ps_final(FI i) : SV_Target {\n"
"  float2 uv = i.uv;\n"
"  float3 o;\n"
"  if (f_fx.y > 0.0) {\n"
"    float v = 1.0;\n"
"    if (f_fx.y > 1.5) {\n"
"      float2 c = uv * 2.0 - 1.0;\n"
"      c *= 1.0 + f_crt.w * float2(c.y * c.y, c.x * c.x);\n"
"      uv = c * 0.5 + 0.5;\n"
"      if (any(uv < 0.0) || any(uv > 1.0)) return float4(0, 0, 0, 1);\n"
"      float2 e = smoothstep(0.0, 0.006, uv) * smoothstep(0.0, 0.006, 1.0 - uv);\n"
"      v = e.x * e.y * (1.0 - 0.12 * dot(c, c));\n"
"    }\n"
"    o = crt(uv, i.p.xy) * v;\n"
"  } else {\n"
"    o = tolin(sharpen(uv));\n"
"  }\n"
/* HDR: scRGB (linear, 1.0 = 80 nits). Most of the range keeps the SDR
 * picture at paper white; above a knee, brightness rises smoothly to the
 * peak (with matching slope at the knee), the hue kept. */
"  if (f_hdr.x > 0.0) {\n"
"    float Y = dot(o, float3(0.2126, 0.7152, 0.0722));\n"
"    float t = saturate((Y - 0.55) / 0.45);\n"
"    float n = Y * f_hdr.y + max(f_hdr.z - f_hdr.y, 0.0) * t * t;\n"
"    return float4(Y > 1e-5 ? o * (n / Y) : o * f_hdr.y, 1);\n"
"  }\n"
"  return float4(pow(saturate(o), 1.0 / 2.2), 1);\n"
"}\n";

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
    uint32_t ext[4];
    float    tsz[4][4];
    float    ws[4];
    float    bm[4][4];
    float    bl[4][4];
} DrawCB;

typedef struct { float clear[4]; float uvscale[4]; } MiscCB;

/* ── Device ────────────────────────────────────────────────────────────── */

#define VB_BYTES (16u << 20)

static ID3D11Device             *s_dev;
static ID3D11DeviceContext      *s_ctx;
static ID3D11VertexShader       *s_vs, *s_vs_full;
static ID3D11GeometryShader     *s_gs, *s_gs_cd;   /* sprite boxes; _cd: vertex programs */
static ID3D11PixelShader        *s_ps, *s_ps_clear, *s_ps_present;
static ID3D11InputLayout        *s_layout;
static ID3D11Buffer             *s_vb, *s_cb, *s_cb_misc;
static uint32_t                  s_vb_pos = VB_BYTES;
static ID3D11RasterizerState    *s_rs[3];          /* cull none, front, back */
static ID3D11SamplerState       *s_samp_linear;
static ID3D11DepthStencilState  *s_ds_off;
static ID3D11BlendState         *s_bs_opaque;
static int                       s_failed;
static uint32_t                  s_scale = 1;      /* RECOMP_GPU_SCALE */
/* Internal pixels per guest pixel, per axis: s_scale both ways, except in
 * anamorphic widescreen (RECOMP_VIDEO_WIDESCREEN=1), where the title draws
 * a 16:9 view into its 4:3 surface and x gets 4/3 more, so the picture
 * stretched to 16:9 has square pixels. */
static uint32_t                  s_sx = 1, s_sy = 1;
static int                       s_wide;            /* present at 16:9 */
static uint32_t                  s_frame;
static uint32_t                  s_draw_seq;
static int                       s_filter_override; /* 0 title, 1 point, 2 aniso */
static UINT                      s_aniso = 16;      /* mipmapped textures; 0 off */
static int                       s_edge_clamp = 1;  /* RECOMP_GPU_SPRITE_CLAMP */
static UINT                      s_msaa = 1;        /* RECOMP_GPU_AA: samples per pixel */
static int                       s_post_aa;         /* RECOMP_GPU_AA: 0, POST_EDGE, POST_SMAA */
#define POST_EDGE 1                                 /* ps_edge, s_hlsl_post */
#define POST_SMAA 2                                 /* SMAA 1x, smaa/ */
static ID3D11PixelShader        *s_ps_edge, *s_ps_down, *s_ps_blit;
/* The output pass (s_hlsl_final): its settings, and the scaled image it
 * reads, the size of the picture on the window. */
static float                     s_sharpen;         /* RECOMP_GPU_SHARPEN, 0-1 */
static int                       s_crt;             /* RECOMP_GPU_CRT: 0, 1 flat, 2 curved */
static int                       s_hdr_want;        /* RECOMP_GPU_HDR */
static int                       s_hdr;             /* ... and the display is in HDR */
static float                     s_hdr_white = 200.0f, s_hdr_peak;   /* nits */
static ID3D11PixelShader        *s_ps_final;
static ID3D11Buffer             *s_cb_final;
static ID3D11Texture2D          *s_out_tex;
static ID3D11RenderTargetView   *s_out_rtv;
static ID3D11ShaderResourceView *s_out_srv;
static uint32_t                  s_out_w, s_out_h;
static ID3D11Texture2D          *s_post_tex;       /* the edge pass's output */
static ID3D11RenderTargetView   *s_post_rtv;
static ID3D11ShaderResourceView *s_post_srv;
static uint32_t                  s_post_w, s_post_h;
static int                       s_texpack;         /* RECOMP_GPU_TEX_PACK / _DUMP */
static int                       s_cull;
/* Polygon offset (Nv2aRenderState.poly_offset_*); RECOMP_GPU_POLY_OFFSET=0
 * ignores it. The units move the depth in the vertex shader (g_vp.w); the
 * slope term is the rasteriser's slope-scaled bias, one state per value. */
static int                       s_poly_offset;
/* RECOMP_GPU_BLEND_ZBIAS=<units>: blended draws that test depth are moved
 * that many depth-buffer units toward the eye (default 0). A title can lay
 * a blended layer -- grime, a shadow -- a few units over the surface it
 * covers, closer than its own float vertex math resolves at that depth:
 * JSRF's Benten-cho grime sits ~6 units over its walls near z = 16762600
 * of 16777215, where the vertex program's z moves 5-10 units from frame to
 * frame as the camera sways, and every so often the grime fell behind the
 * wall and the bare wall flashed through in pale patches. z is perspective,
 * so a few units are a fraction of a world unit far off and next to nothing
 * up close. */
static float                     s_blend_zbias;
/* RECOMP_GPU_VOLUME_ZBIAS=<units>: stencil shadow volumes (depth test on,
 * depth writes off, a stencil op that writes) are moved that many units in
 * the direction that passes their depth test (default 0). A volume whose
 * faces lie on the caster's own surface ties with it, and on NV2A the tie
 * resolves the same way every frame (integer depth). Here the float depth
 * of two different vertex paths decides it, and it flips from frame to
 * frame: JSRF's title flythrough draws its volumes with GEQUAL, back faces
 * incrementing and front faces decrementing, and the front faces lying on
 * the stairs lost the tie on some frames, so the stair shadows blinked.
 * Such draws are also left out of RECOMP_GPU_BLEND_ZBIAS (they blend
 * ZERO/ONE), which moved them toward the eye: the losing direction. */
static float                     s_volume_zbias;
static float                     s_screen_offset; /* RECOMP_GPU_SCREEN_OFFSET */
static int stencil_volume(const Nv2aRenderState *rs)
{
    return rs->stencil_enable && rs->depth_test_enable && !rs->depth_write
        && (rs->stencil_fail != 0x1E00 || rs->stencil_zfail != 0x1E00
            || rs->stencil_zpass != 0x1E00);
}
typedef struct { int cull; float slope; ID3D11RasterizerState *rs; } RsSlope;
static RsSlope                   s_rs_slope[32];
static int                       s_rs_slope_n;

static ID3D11RasterizerState *rs_with_slope(int cull, float slope)
{
    D3D11_RASTERIZER_DESC r;
    int i;
    if (slope == 0.0f)
        return s_rs[cull];
    for (i = 0; i < s_rs_slope_n; i++)
        if (s_rs_slope[i].cull == cull && s_rs_slope[i].slope == slope)
            return s_rs_slope[i].rs;
    if (s_rs_slope_n == (int)(sizeof s_rs_slope / sizeof s_rs_slope[0]))
        return s_rs[cull];
    ID3D11RasterizerState_GetDesc(s_rs[cull], &r);
    r.SlopeScaledDepthBias = slope;
    if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &r, &s_rs_slope[s_rs_slope_n].rs)))
        return s_rs[cull];
    s_rs_slope[s_rs_slope_n].cull = cull;
    s_rs_slope[s_rs_slope_n].slope = slope;
    return s_rs_slope[s_rs_slope_n++].rs;
}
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

static ID3DBlob *compile_src_flags(const char *src, size_t len, const char *entry,
                                   const char *target, UINT flags)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, len, "nv2a_d3d11", NULL, NULL,
                            entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3 | flags, 0,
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

static ID3DBlob *compile_src(const char *src, size_t len, const char *entry,
                             const char *target)
{
    return compile_src_flags(src, len, entry, target, 0);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    return compile_src(s_hlsl, sizeof s_hlsl - 1, entry, target);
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

static int make_ps_post(const char *entry, ID3D11PixelShader **out)
{
    ID3DBlob *b = compile_src(s_hlsl_post, sizeof s_hlsl_post - 1, entry, "ps_5_0");
    HRESULT hr;
    if (!b)
        return 0;
    hr = ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                        ID3D10Blob_GetBufferSize(b), NULL, out);
    ID3D10Blob_Release(b);
    return SUCCEEDED(hr);
}

/* The sprite-box geometry shader (s_hlsl gs), for s_hlsl's vs (`clip` 0) or
 * for nv2a_vsh_hlsl.c's, whose output also has clip distances. */
static int make_gs(int clip, ID3D11GeometryShader **out)
{
    static const char cd[] = "#define GS_CD 1\n";
    size_t n = sizeof s_hlsl - 1, h = clip ? sizeof cd - 1 : 0;
    char *src = (char *)malloc(n + h);
    ID3DBlob *b;
    HRESULT hr = E_FAIL;

    if (!src)
        return 0;
    memcpy(src, cd, h);
    memcpy(src + h, s_hlsl, n);
    if ((b = compile_src(src, n + h, "gs", "gs_5_0")) != NULL) {
        hr = ID3D11Device_CreateGeometryShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                               ID3D10Blob_GetBufferSize(b), NULL, out);
        ID3D10Blob_Release(b);
    }
    free(src);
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

static void ps_variants_init(void);

/* RECOMP_GPU_ADAPTER: which graphics card draws. `high` (a gaming laptop's
 * own card) or `low` (its integrated one), as Windows ranks them; unset or
 * `default`: the card driving the main display -- on a laptop whose main
 * display hangs off the integrated GPU, that one, however slow. NULL means
 * the default. */
static IDXGIAdapter1 *pick_adapter(void)
{
    const char *e = getenv("RECOMP_GPU_ADAPTER");
    DXGI_GPU_PREFERENCE pref;
    IDXGIFactory1 *f1 = NULL;
    IDXGIFactory6 *f6 = NULL;
    IDXGIAdapter1 *ad = NULL;

    if (!e || !*e || !_stricmp(e, "default"))
        return NULL;
    if (!_stricmp(e, "high") || !_stricmp(e, "high_performance"))
        pref = DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
    else if (!_stricmp(e, "low") || !_stricmp(e, "power_saving"))
        pref = DXGI_GPU_PREFERENCE_MINIMUM_POWER;
    else
        return NULL;
    if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f1))
        && SUCCEEDED(IDXGIFactory1_QueryInterface(f1, &IID_IDXGIFactory6, (void **)&f6))
        && FAILED(IDXGIFactory6_EnumAdapterByGpuPreference(f6, 0, pref, &IID_IDXGIAdapter1,
                                                           (void **)&ad)))
        ad = NULL;
    if (f6) IDXGIFactory6_Release(f6);
    if (f1) IDXGIFactory1_Release(f1);
    return ad;
}

static int ensure_device(void)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    IDXGIAdapter1 *ad;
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
    ad = pick_adapter();
    hr = D3D11CreateDevice((IDXGIAdapter *)ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL,
                           flags, &fl, 1, D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
        fprintf(stderr, "  [GPU-D3D11] no debug layer; continuing without\n");
        hr = D3D11CreateDevice((IDXGIAdapter *)ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                               NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                               D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    }
    if (ad)
        IDXGIAdapter1_Release(ad);
    if (FAILED(hr)) {
        d3d_log("D3D11CreateDevice", hr);
        return 0;
    }
    {
        /* Which card, for the log: on a laptop it is not always the one
         * expected. */
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *a = NULL;
        DXGI_ADAPTER_DESC d;
        if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
            && SUCCEEDED(IDXGIDevice_GetAdapter(dd, &a))
            && SUCCEEDED(IDXGIAdapter_GetDesc(a, &d)))
            fprintf(stderr, "  [GPU-D3D11] adapter: %ls (%u MB video memory)\n", d.Description,
                    (unsigned)(d.DedicatedVideoMemory >> 20));
        if (a) IDXGIAdapter_Release(a);
        if (dd) IDXGIDevice_Release(dd);
    }
    while (s_msaa > 1) {
        UINT qc = 0, qd = 0;
        if (SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(s_dev,
                          DXGI_FORMAT_B8G8R8A8_UNORM, s_msaa, &qc)) && qc
            && SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(s_dev,
                          DXGI_FORMAT_D32_FLOAT_S8X24_UINT, s_msaa, &qd)) && qd)
            break;
        fprintf(stderr, "  [GPU-D3D11] %ux MSAA not supported\n", s_msaa);
        s_msaa >>= 1;
    }
    if (!make_vs("vs", &s_vs, &vsb) || !make_vs("vs_full", &s_vs_full, NULL)
        || !make_ps("ps", &s_ps) || !make_ps("ps_clear", &s_ps_clear)
        || !make_ps("ps_present", &s_ps_present)
        || !make_ps_post("ps_blit", &s_ps_blit) || !make_ps_post("ps_edge", &s_ps_edge)
        || !make_ps_post("ps_down", &s_ps_down)
        || !make_gs(0, &s_gs) || !make_gs(1, &s_gs_cd)) {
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
    if (s_post_aa == POST_SMAA && !smaa_init()) {
        fprintf(stderr, "  [GPU-D3D11] SMAA unavailable; using edge smoothing\n");
        s_post_aa = POST_EDGE;
    }
    ps_variants_init();
    s_failed = 0;
    fprintf(stderr, "  [GPU-D3D11] device ready (internal scale %ux, MSAA %ux%s)\n",
            s_scale, s_msaa, s_post_aa == POST_SMAA ? ", SMAA"
                             : s_post_aa ? ", edge smoothing" : "");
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
    ID3D11Texture2D          *tex;      /* single-sampled: what is read */
    ID3D11RenderTargetView   *rtv;      /* what is drawn to: tex, or ms */
    ID3D11ShaderResourceView *srv;
    ID3D11Texture2D          *ms;       /* MSAA: drawn to, resolved into tex */
    int                       dirty;    /* ms holds pixels tex does not */
    ID3D11Texture2D          *copy;     /* sampled while bound: a snapshot */
    ID3D11ShaderResourceView *copy_srv;
    uint32_t copy_seq;
    int hp_screen;                      /* Hor+: shown across a 4:3 screen (hp_mark_sources) */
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
    if (rt->ms)       ID3D11Texture2D_Release(rt->ms);
    memset(rt, 0, sizeof *rt);
}

static int make_color_tex_ms(uint32_t w, uint32_t h, UINT bind, UINT samples,
                            ID3D11Texture2D **tex)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = samples;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, tex));
}

static int make_color_tex(uint32_t w, uint32_t h, UINT bind, ID3D11Texture2D **tex)
{
    return make_color_tex_ms(w, h, bind, 1, tex);
}

/* With MSAA (s_msaa > 1) a target is drawn into a multisampled texture and
 * resolved into `tex` only when something reads it: a texture stage, the
 * present, a readback. */
static unsigned s_rt_made, s_zb_made, s_rt_snaps;  /* since the last flip, for [HITCH] */

/* Addresses of targets Hor+ has seen shown across the screen: a target is
 * freed when unused for a while, and one made again at the same address
 * starts pressed, not a frame late (each boost began with a stretched frame). */
#define HP_VAS 16
static uint32_t s_hp_vas[HP_VAS];
static unsigned s_hp_nvas;

static int hp_va_marked(uint32_t va)
{
    unsigned i;
    for (i = 0; i < s_hp_nvas && i < HP_VAS; i++)
        if (s_hp_vas[i] == va)
            return 1;
    return 0;
}

static int rt_create(Rt *rt, uint32_t w, uint32_t h)
{
    ID3D11Texture2D *draw;
    s_rt_made++;
    if (!make_color_tex(w * s_sx, h * s_sy,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &rt->tex)
        || (s_msaa > 1 && !make_color_tex_ms(w * s_sx, h * s_sy,
                                             D3D11_BIND_RENDER_TARGET, s_msaa, &rt->ms)))
        return 0;
    draw = rt->ms ? rt->ms : rt->tex;
    if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)draw,
                                                   NULL, &rt->rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)rt->tex,
                                                        NULL, &rt->srv)))
        return 0;
    rt->w = w;
    rt->h = h;
    return 1;
}

static void rt_resolve(Rt *rt)
{
    if (rt->ms && rt->dirty)
        ID3D11DeviceContext_ResolveSubresource(s_ctx, (ID3D11Resource *)rt->tex, 0,
                                               (ID3D11Resource *)rt->ms, 0,
                                               DXGI_FORMAT_B8G8R8A8_UNORM);
    rt->dirty = 0;
}

static void blit_into(Rt *rt, uint32_t w, uint32_t h);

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
        box.right = old.w * s_sx; box.bottom = old.h * s_sy; box.back = 1;
        rt_resolve(&old);
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)rt->tex, 0, 0, 0, 0,
                                                  (ID3D11Resource *)old.tex, 0, &box);
        /* A multisampled copy takes the whole texture: draw the old pixels
         * into the new one instead (their samples become one colour). */
        if (rt->ms)
            blit_into(rt, old.w * s_sx, old.h * s_sy);
        rt->va = old.va;
        rt->region_w = old.region_w; rt->region_h = old.region_h;
        rt->hp_screen = old.hp_screen;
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
        rt->hp_screen = hp_va_marked(rt->va);
        rt->mem_hash = rt_mem_hash(rt);
        {
            static const float zero[4] = {0, 0, 0, 0};
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, zero);
            rt->dirty = 1;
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

/* Depth is stored reversed, as a float: (zmax - z) * 2^-bits, z in the
 * guest's depth units. JSRF stacks flat menu layers 1-2 units apart near the
 * far end (z ~ 16763300 of 16777215); stored as z / zmax that is 0.9992,
 * where a float -- and the D24 conversion -- resolves only about one unit, so
 * after the rasteriser's z*w/w the layers tie and the wrong one wins.
 * Near 0 a float keeps a small fraction of a unit. Depth tests are mapped
 * the other way round (map_depth_cmp) and clears store zmax - value. */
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
    s_zb_made++;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    td.SampleDesc.Count = s_msaa;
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
                                              D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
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
    int hd;                             /* drawing a texture pack's image */
    int hd_tex;                         /* `tex` was made for one (mips) */
    uint32_t tw, th;                    /* `tex`'s size */
    uint32_t changes;                   /* times the title rewrote it */
    uint64_t pack_key;                  /* its texture pack image, 0: none */
    int shared;                         /* tex/srv are an Hd's (references) */
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} Tex;

/* Texture pack images on the GPU, by key: every Tex showing the same image
 * holds a reference to one texture, and a title re-uploading a texture it
 * showed before gets it back without decoding the PNG again. Kept until
 * RECOMP_GPU_TEX_PACK_MB (default 2048) of them is exceeded, then the least
 * recently drawn go first (a Tex still drawing one keeps it alive). */
#define HD_MAX     4096
#define HD_BUCKETS 1024

typedef struct {
    uint64_t key;
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
    uint32_t w, h, used_frame;
    uint64_t bytes;
    int next;                           /* bucket chain, -1 ends */
} Hd;

static Hd       s_hd[HD_MAX];
static int      s_hd_bucket[HD_BUCKETS];
static int      s_hd_free[HD_MAX], s_hd_nfree = -1;
static uint64_t s_hd_bytes, s_hd_budget;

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
    e->shared = 0;
}

static void hd_init(void)
{
    const char *v = getenv("RECOMP_GPU_TEX_PACK_MB");
    int i, mb = v ? atoi(v) : 0;
    for (i = 0; i < HD_BUCKETS; i++)
        s_hd_bucket[i] = -1;
    for (i = 0; i < HD_MAX; i++)
        s_hd_free[i] = HD_MAX - 1 - i;
    s_hd_nfree = HD_MAX;
    s_hd_budget = (uint64_t)(mb > 0 ? mb : 2048) << 20;
}

static unsigned hd_bucket(uint64_t key)
{
    return (unsigned)((key ^ (key >> 29)) % HD_BUCKETS);
}

static Hd *hd_find(uint64_t key)
{
    int i;
    if (s_hd_nfree < 0)
        return NULL;
    for (i = s_hd_bucket[hd_bucket(key)]; i >= 0; i = s_hd[i].next)
        if (s_hd[i].key == key)
            return &s_hd[i];
    return NULL;
}

static void hd_drop(int idx)
{
    Hd *d = &s_hd[idx];
    int *link = &s_hd_bucket[hd_bucket(d->key)];
    while (*link != idx)
        link = &s_hd[*link].next;
    *link = d->next;
    ID3D11ShaderResourceView_Release(d->srv);
    ID3D11Texture2D_Release(d->tex);
    s_hd_bytes -= d->bytes;
    memset(d, 0, sizeof *d);
    s_hd_free[s_hd_nfree++] = idx;
}

/* Least recently drawn first, until `need` more bytes fit the budget (or
 * the rest were all drawn in the last couple of frames). */
static void hd_evict(uint64_t need)
{
    while (s_hd_bytes + need > s_hd_budget || !s_hd_nfree) {
        int i, best = -1;
        for (i = 0; i < HD_MAX; i++)
            if (s_hd[i].srv && s_frame - s_hd[i].used_frame > 2
                && (best < 0 || s_hd[i].used_frame < s_hd[best].used_frame))
                best = i;
        if (best < 0)
            return;
        hd_drop(best);
    }
}

/* A pack image as a GPU texture with its mip chain (an upscaled image is
 * minified on screen, and without mips it would shimmer). Runs on a
 * decoding thread (tex_pack_set_prepare): making and filling the texture
 * and its mips on the render thread cost 18-27 ms a frame for the first
 * frames of a level, about four 2048x2048 images each. The mips are made on
 * the CPU, so the texture is complete when created and the immediate
 * context is never touched. */
typedef struct {
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} HdImage;

static void *hd_prepare(const uint32_t *pix, uint32_t w, uint32_t h)
{
    D3D11_SUBRESOURCE_DATA init[16];
    D3D11_TEXTURE2D_DESC td;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    uint32_t levels = tex_pack_mip_levels(w, h), l, lw = w, lh = h;
    uint32_t *mips = NULL;
    const uint32_t *p;
    HdImage *img;

    if (levels > 16)
        return NULL;
    if (levels > 1 && (mips = tex_pack_mips(pix, w, h)) == NULL)
        return NULL;
    if ((img = (HdImage *)calloc(1, sizeof *img)) == NULL) {
        free(mips);
        return NULL;
    }
    init[0].pSysMem = pix;
    init[0].SysMemPitch = w * 4;
    init[0].SysMemSlicePitch = 0;
    for (l = 1, p = mips; l < levels; l++) {
        lw = lw > 1 ? lw / 2 : 1;
        lh = lh > 1 ? lh / 2 : 1;
        init[l].pSysMem = p;
        init[l].SysMemPitch = lw * 4;
        init[l].SysMemSlicePitch = 0;
        p += (size_t)lw * lh;
    }
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = levels;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    memset(&sd, 0, sizeof sd);
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = (UINT)-1;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, init, &img->tex))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)img->tex,
                                                        &sd, &img->srv))) {
        if (img->tex) ID3D11Texture2D_Release(img->tex);
        free(img);
        img = NULL;
        fprintf(stderr, "  [TEXPACK] no video memory for a %ux%u image\n", w, h);
    }
    free(mips);
    return img;
}

static void hd_image_free(HdImage *img)
{
    ID3D11ShaderResourceView_Release(img->srv);
    ID3D11Texture2D_Release(img->tex);
    free(img);
}

/* A finished pack image into the table, which takes over `img`. */
static void hd_add(uint64_t key, HdImage *img, uint32_t w, uint32_t h)
{
    uint64_t bytes = (uint64_t)w * h * 4 * 4 / 3;
    Hd *d;
    int idx;

    if (s_hd_nfree < 0)
        hd_init();
    if (hd_find(key)) {
        hd_image_free(img);
        return;
    }
    hd_evict(bytes);
    if (!s_hd_nfree) {
        hd_image_free(img);
        return;
    }
    idx = s_hd_free[--s_hd_nfree];
    d = &s_hd[idx];
    d->tex = img->tex;
    d->srv = img->srv;
    free(img);
    d->key = key;
    d->w = w;
    d->h = h;
    d->bytes = bytes;
    d->used_frame = s_frame;
    d->next = s_hd_bucket[hd_bucket(key)];
    s_hd_bucket[hd_bucket(key)] = idx;
    s_hd_bytes += bytes;
}

/* Once a frame: the images the decoders finished, already on the GPU. */
static void hd_pump(void)
{
    uint64_t key;
    uint32_t w, h;
    void *img;
    while (tex_pack_poll(&key, &img, &w, &h))
        if (img)
            hd_add(key, (HdImage *)img, w, h);
}

/* Makes `e` draw the pack image `d` (a reference, not a copy). */
static void tex_share(Tex *e, Hd *d)
{
    if (e->tex)
        tex_release(e);
    e->tex = d->tex;
    e->srv = d->srv;
    ID3D11Texture2D_AddRef(e->tex);
    ID3D11ShaderResourceView_AddRef(e->srv);
    e->shared = 1;
    e->hd = 1;
    e->hd_tex = 1;
    e->tw = d->w;
    e->th = d->h;
    d->used_frame = s_frame;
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
    /* Texture packs (tex_pack.h): dump the image, or draw the pack's in its
     * place: at once if it is on the GPU already (Hd), else the title's own
     * until the decoders have it (tex_get swaps it in). A texture the title
     * rewrites often (a movie, a dynamic map) is not dumped after its first
     * few versions. */
    e->hd = 0;
    e->pack_key = 0;
    if (s_texpack && !t->cube) {
        uint64_t key = tex_pack_key(pix, w, h);
        Hd *d;
        if (e->changes < 4)
            tex_pack_dump(key, pix, w, h);
        if ((d = hd_find(key)) != NULL) {
            e->pack_key = key;
            tex_share(e, d);
            free(pix);
            return 1;
        }
        if (tex_pack_request(key))
            e->pack_key = key;
    }
    if (e->tex && (e->shared || e->tw != w || e->th != h || e->hd_tex != e->hd))
        tex_release(e);
    if (!e->tex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        int gen = e->mips || e->hd;
        memset(&td, 0, sizeof td);
        td.Width = w; td.Height = h;
        td.MipLevels = gen ? 0 : 1;
        td.ArraySize = faces;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (gen ? D3D11_BIND_RENDER_TARGET : 0);
        td.MiscFlags = (gen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0)
                     | (t->cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0);
        e->tw = w;
        e->th = h;
        e->hd_tex = e->hd;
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
        if (e->mips || e->hd) {
            ID3D11Texture2D_GetDesc(e->tex, &td);
            mipcount = td.MipLevels;
        }
        for (f = 0; f < faces; f++)
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex,
                                                  f * mipcount, NULL,
                                                  pix + (size_t)w * h * f, w * 4, 0);
    }
    if (e->mips || e->hd)
        ID3D11DeviceContext_GenerateMips(s_ctx, e->srv);
    free(pix);
    return 1;
}

static int tex_wants_mips(const Nv2aTexture *t)
{
    uint32_t min = (t->filter >> 16) & 0xFF;
    return t->levels > 1 && min >= 3 && t->width > 1 && t->height > 1;
}

/* `hd`: set when the view is a texture pack's image (it has mips). */
static ID3D11ShaderResourceView *tex_get(const Nv2aTexture *t, int *hd)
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
        if (!s_tex_nfree) {
            static int n;
            if (n++ < 10)
                fprintf(stderr, "  [GPU-D3D11] texture cache full (frame %u)\n", s_frame);
            return NULL;
        }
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
            if (h != e->hash)
                e->changes++;
            e->hash = h;
            e->key = *t;
            if (!tex_upload(e))
                tex_release(e);
        } else if (e->pack_key) {
            /* Its pack image finished decoding: draw that from now on. */
            Hd *d = hd_find(e->pack_key);
            if (d && !e->shared)
                tex_share(e, d);
            else if (d)
                d->used_frame = s_frame;
        }
    }
    if (!e->srv) {
        /* Drawn untextured (white) this frame. Rare; worth knowing which. */
        static int n;
        if (n < 40) {
            n++;
            fprintf(stderr, "  [GPU-D3D11] texture %ux%u fmt 0x%X at 0x%08X not available "
                    "(frame %u)\n", t->width, t->height, (unsigned)t->color,
                    (unsigned)t->offset, s_frame);
        }
    }
    e->used_frame = s_frame;
    *hd = e->srv ? e->hd : 0;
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

/* The depth buffer holds zmax - z (see zb_get), so every ordered test
 * turns round. */
static D3D11_COMPARISON_FUNC map_depth_cmp(uint32_t f)
{
    switch (map_cmp(f)) {
    case D3D11_COMPARISON_LESS:          return D3D11_COMPARISON_GREATER;
    case D3D11_COMPARISON_LESS_EQUAL:    return D3D11_COMPARISON_GREATER_EQUAL;
    case D3D11_COMPARISON_GREATER:       return D3D11_COMPARISON_LESS;
    case D3D11_COMPARISON_GREATER_EQUAL: return D3D11_COMPARISON_LESS_EQUAL;
    default:                             return map_cmp(f);
    }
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
    /* Textures the title mipmaps are 3D surfaces seen at an angle; the 2D
     * art (menus, HUD, fonts) has no mips and keeps the title's filter. */
    if (has_mips && min_lin && s_aniso > 1) {
        d.Filter = D3D11_FILTER_ANISOTROPIC;
        d.MaxAnisotropy = s_aniso;
    }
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
    /* SET_TEXTURE_FILTER MIPMAP_LOD_BIAS: bits 0-12, signed, 8 fraction bits. */
    if (has_mips)
        d.MipLODBias = (float)(((int32_t)(t->filter << 19)) >> 19) / 256.0f;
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
 * fixed uv of a non-combiner batch). Returns whether the stage samples a
 * 2D texture without mips (2D art, a render target), whose sprites the
 * geometry shader keeps from sampling past their edges (s_hlsl gs). */
static int bind_stage(int st, const Nv2aTexture *t, Rt *bound, int texel_uv,
                       ID3D11ShaderResourceView **srv2d, ID3D11ShaderResourceView **srvcube,
                       ID3D11SamplerState **samp, float out[4], float tsz[4])
{
    Rt *src;
    int rect;

    out[0] = out[1] = 1.0f; out[2] = 0.0f; out[3] = 0.0f;
    tsz[0] = tsz[1] = 1.0f;
    *samp = s_samp_linear;
    if (!t)
        return 0;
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
                if (!make_color_tex(src->w * s_sx, src->h * s_sy,
                                    D3D11_BIND_SHADER_RESOURCE, &src->copy)
                    || FAILED(ID3D11Device_CreateShaderResourceView(
                           s_dev, (ID3D11Resource *)src->copy, NULL, &src->copy_srv))) {
                    out[2] = 0.0f;
                    return 0;
                }
                src->copy_seq = 0;
            }
            if (src->copy_seq != s_draw_seq) {
                if (src->ms)
                    ID3D11DeviceContext_ResolveSubresource(s_ctx, (ID3D11Resource *)src->copy, 0,
                                                           (ID3D11Resource *)src->ms, 0,
                                                           DXGI_FORMAT_B8G8R8A8_UNORM);
                else
                    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)src->copy,
                                                     (ID3D11Resource *)src->tex);
                src->copy_seq = s_draw_seq;
                s_rt_snaps++;
            }
            srv2d[st] = src->copy_srv;
        } else {
            rt_resolve(src);
            srv2d[st] = src->srv;
        }
        tsz[0] = (float)(src->w * s_sx);
        tsz[1] = (float)(src->h * s_sy);
        /* Sampled as a format without alpha (JSRF's boost blur reads its
         * scene targets as R5G6B5): alpha is 1, not what the target holds. */
        tsz[2] = nv2a_tex_color_no_alpha(t->color) ? 1.0f : 0.0f;
        *samp = texture_sampler(t, 0);
        return 1;
    }
    {
        int hd = 0;
        ID3D11ShaderResourceView *v = tex_get(t, &hd);
        if (!v)
            return 0;
        if (t->cube)
            srvcube[st] = v;
        else
            srv2d[st] = v;
        out[0] = rect ? 1.0f / (float)t->width : 1.0f;
        out[1] = rect ? 1.0f / (float)t->height : 1.0f;
        out[2] = 1.0f;
        out[3] = t->cube ? 1.0f : 0.0f;
        /* The title's texel grid, also for a texture pack's image: an
         * upscale blends a sprite's edge texels with whatever lay beside
         * them in the atlas, about one original texel deep, and clamping
         * half an original texel in keeps that out, as at 1x. */
        tsz[0] = (float)t->width;
        tsz[1] = (float)t->height;
        *samp = texture_sampler(t, tex_wants_mips(t) || hd);
        return !t->cube && !tex_wants_mips(t);
    }
}

static void set_target(Rt *rt, Zb *zb, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rt->rtv, zb ? zb->dsv : NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)(rt->w * s_sx);
    vp.Height = (float)(rt->h * s_sy);
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    sc.left = (LONG)(sx * s_sx);
    sc.top = (LONG)(sy * s_sy);
    sc.right = (LONG)((sx + sw) * s_sx);
    sc.bottom = (LONG)((sy + sh) * s_sy);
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

/* ── Specialised pixel shaders ─────────────────────────────────────────────
 *
 * The uber shader decodes the combiner words per pixel, through an
 * indexable register file the GPU keeps in local memory: at 2x scale and up
 * it saturates the GPU. Each distinct combiner setup gets its own pixel
 * shader instead -- the same HLSL with the K_ macros bound to literals (see
 * the top of s_hlsl), ~20-100 instructions where the uber shader has ~1200.
 *
 * Variants are compiled on a background thread; until one is ready its draws
 * use the uber shader, which gives the same pixels, so a new setup never
 * stalls a frame. Compiled code can be kept on disk across runs.
 *
 *   RECOMP_GPU_UBERSHADER=1         uber shader only
 *   RECOMP_GPU_SHADER_SYNC=1        compile on the draw (deterministic frames)
 *   RECOMP_GPU_SHADER_CACHE=<dir>   keep compiled variants in <dir>
 *   RECOMP_GPU_SHADER_LOG=1         log each new variant
 *   RECOMP_GPU_SHADER_CHECK=1       draw each variant's first batches with
 *                                   both shaders and log any pixel that differs
 */

/* What the specialised shader is compiled from: every field the HLSL reads
 * through a K_ macro, derived from the Draw cbuffer so the two can't drift. */
typedef struct {
    uint32_t misc;          /* mode, alpha test, stage count, flags, tex/cube masks */
    uint32_t clip, prog, fin0, fin1;
    uint32_t rc[8][4];
} PsKey;

#define PS_SLOTS 4096u
#define VS_SLOTS 1024u
#define PS_CACHE_VERSION 1u     /* bump when ps_header or PsKey changes */

enum { PS_EMPTY, PS_PENDING, PS_READY, PS_FAILED };

typedef struct {
    PsKey key;
    uint64_t hash;
    volatile LONG state;
    ID3D11PixelShader *ps;
    uint32_t checks, checked_px;   /* RECOMP_GPU_SHADER_CHECK draws, pixels */
} PsVariant;

static PsVariant          s_psv[PS_SLOTS];
static int                s_psv_mode;        /* 0 uber only, 1 background, 2 on the draw */
static int                s_psv_log;
static int                s_psv_check;
static char               s_psv_dir[MAX_PATH];
static uint64_t           s_hlsl_hash;
static volatile LONG      s_psv_built, s_psv_loaded, s_psv_failed;
static CRITICAL_SECTION   s_psq_lock;
static CONDITION_VARIABLE s_psq_cv;
/* Each PS slot and each VS slot (vs_for, bit 31 set) is queued at most once. */
#define PSQ_SIZE (PS_SLOTS + VS_SLOTS)
static uint32_t           s_psq[PSQ_SIZE];
static uint32_t           s_psq_head, s_psq_tail;
static HANDLE             s_psq_thread;

static void ps_key(const DrawCB *cb, PsKey *k)
{
    uint32_t mode = cb->flags[3], n, st;

    memset(k, 0, sizeof *k);
    k->misc = mode;
    if (cb->alpha[0])
        k->misc |= 1u << 2 | (cb->alpha[1] & 7u) << 3;
    if (cb->ext[0])
        k->misc |= 1u << 21;                 /* w-buffer */
    if (mode != 2)
        return;
    n = cb->fin[3];
    k->misc |= n << 6 | (cb->fin[2] ? 1u : 0u) << 10 | (cb->flags[0] & 1u) << 11
             | (cb->flags[1] ? 1u : 0u) << 12;
    for (st = 0; st < 4; st++) {
        if (cb->st[st][2] > 0.0f) k->misc |= 1u << (13 + st);
        if (cb->st[st][3] > 0.0f) k->misc |= 1u << (17 + st);
    }
    k->clip = cb->flags[2];
    k->prog = cb->alpha[3];
    k->fin0 = cb->fin[0];
    k->fin1 = cb->fin[1];
    memcpy(k->rc, cb->rc, n * sizeof k->rc[0]);
}

/* The header that turns s_hlsl into the variant for `k`. */
static size_t ps_header(const PsKey *k, char *buf, size_t cap)
{
    uint32_t n = (k->misc >> 6) & 15, s;
    size_t len = (size_t)snprintf(buf, cap,
        "#define SPEC 1\n"
        "#define K_MODE   %uu\n#define K_FIN0 0x%08Xu\n#define K_FIN1 0x%08Xu\n"
        "#define K_HASFIN %uu\n#define K_MUX %uu\n#define K_T0A %uu\n"
        "#define K_CLIP 0x%08Xu\n#define K_PROG 0x%08Xu\n"
        "#define K_ATEST  %uu\n#define K_AFUNC %uu\n"
        "#define K_TEX(st)  (((0x%Xu >> (st)) & 1) != 0)\n"
        "#define K_CUBE(st) (((0x%Xu >> (st)) & 1) != 0)\n"
        "#define K_WBUF   %u\n"
        "#define RC_STAGES",
        k->misc & 3, k->fin0, k->fin1, (k->misc >> 10) & 1, (k->misc >> 11) & 1,
        (k->misc >> 12) & 1, k->clip, k->prog, (k->misc >> 2) & 1, (k->misc >> 3) & 7,
        (k->misc >> 13) & 15, (k->misc >> 17) & 15, (k->misc >> 21) & 1);
    for (s = 0; s < n && len < cap; s++)
        len += (size_t)snprintf(buf + len, cap - len,
                                " rc_stage(uint4(0x%08Xu,0x%08Xu,0x%08Xu,0x%08Xu), g_c0[%u], g_c1[%u]);",
                                k->rc[s][0], k->rc[s][1], k->rc[s][2], k->rc[s][3], s, s);
    if (len < cap)
        len += (size_t)snprintf(buf + len, cap - len, "\n");
    return len < cap ? len : 0;
}

/* On-disk entry: magic, version, HLSL hash, key, code size, code. */
typedef struct {
    uint32_t magic, version;
    uint64_t hlsl_hash;
    PsKey key;
    uint32_t size;
} PsFileHeader;

#define PS_FILE_MAGIC 0x5032564Eu   /* "NV2P" */

static void ps_path(const PsVariant *v, char *path, size_t cap)
{
    snprintf(path, cap, "%s\\%016llx.nv2aps", s_psv_dir,
             (unsigned long long)(v->hash ^ s_hlsl_hash));
}

static ID3D11PixelShader *ps_load(const PsVariant *v)
{
    char path[MAX_PATH + 32];
    PsFileHeader h;
    ID3D11PixelShader *ps = NULL;
    void *code;
    FILE *f;

    ps_path(v, path, sizeof path);
    if (!(f = fopen(path, "rb")))
        return NULL;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == PS_FILE_MAGIC
        && h.version == PS_CACHE_VERSION && h.hlsl_hash == s_hlsl_hash
        && memcmp(&h.key, &v->key, sizeof h.key) == 0 && h.size && h.size < (1u << 20)
        && (code = malloc(h.size)) != NULL) {
        if (fread(code, h.size, 1, f) == 1
            && FAILED(ID3D11Device_CreatePixelShader(s_dev, code, h.size, NULL, &ps)))
            ps = NULL;
        free(code);
    }
    fclose(f);
    return ps;
}

static void ps_store(const PsVariant *v, ID3DBlob *code)
{
    char path[MAX_PATH + 32], tmp[MAX_PATH + 48];
    PsFileHeader h;
    FILE *f;

    ps_path(v, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
    memset(&h, 0, sizeof h);
    h.magic = PS_FILE_MAGIC;
    h.version = PS_CACHE_VERSION;
    h.hlsl_hash = s_hlsl_hash;
    h.key = v->key;
    h.size = (uint32_t)ID3D10Blob_GetBufferSize(code);
    if (!(f = fopen(tmp, "wb")))
        return;
    if (fwrite(&h, sizeof h, 1, f) == 1
        && fwrite(ID3D10Blob_GetBufferPointer(code), h.size, 1, f) == 1) {
        fclose(f);
        if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
            DeleteFileA(tmp);
        return;
    }
    fclose(f);
    DeleteFileA(tmp);
}

/* Fills in v->ps (or leaves it NULL) and publishes the result. Runs on the
 * compile thread, or on the draw with RECOMP_GPU_SHADER_SYNC. Device
 * creation calls are free-threaded in D3D11. */
static void ps_build(PsVariant *v)
{
    static const size_t hlsl_len = sizeof s_hlsl - 1;
    ID3D11PixelShader *ps = NULL;
    LARGE_INTEGER t0, t1, fq;

    QueryPerformanceCounter(&t0);
    if (s_psv_dir[0] && (ps = ps_load(v)) != NULL) {
        InterlockedIncrement(&s_psv_loaded);
    } else {
        char hdr[2048];
        size_t hl = ps_header(&v->key, hdr, sizeof hdr);
        char *src = hl ? (char *)malloc(hl + hlsl_len) : NULL;
        ID3DBlob *code = NULL;
        if (src) {
            memcpy(src, hdr, hl);
            memcpy(src + hl, s_hlsl, hlsl_len);
            code = compile_src(src, hl + hlsl_len, "ps", "ps_5_0");
            free(src);
        }
        if (code) {
            if (FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                                      ID3D10Blob_GetBufferSize(code), NULL, &ps)))
                ps = NULL;
            else if (s_psv_dir[0])
                ps_store(v, code);
            ID3D10Blob_Release(code);
        }
        if (ps)
            InterlockedIncrement(&s_psv_built);
    }
    if (!ps)
        InterlockedIncrement(&s_psv_failed);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    if (s_psv_log || !ps)
        fprintf(stderr, "  [GPU-D3D11] pixel shader %016llx %s in %.1f ms "
                "(%ld compiled, %ld from disk, %ld failed)\n",
                (unsigned long long)v->hash, ps ? "ready" : "FAILED, uber shader kept",
                (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart,
                s_psv_built, s_psv_loaded, s_psv_failed);
    v->ps = ps;
    InterlockedExchange(&v->state, ps ? PS_READY : PS_FAILED);
}

static void vs_build(uint32_t slot);
static void vsh_init(void);

static DWORD WINAPI ps_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        uint32_t i;
        EnterCriticalSection(&s_psq_lock);
        while (s_psq_head == s_psq_tail)
            SleepConditionVariableCS(&s_psq_cv, &s_psq_lock, INFINITE);
        i = s_psq[s_psq_head++ % PSQ_SIZE];
        LeaveCriticalSection(&s_psq_lock);
        if (i & 0x80000000u)
            vs_build(i & 0x7FFFFFFFu);
        else
            ps_build(&s_psv[i]);
    }
}

static void ps_variants_init(void)
{
    const char *e;

    s_psv_mode = 1;
    if ((e = getenv("RECOMP_GPU_UBERSHADER")) != NULL && e[0] == '1')
        s_psv_mode = 0;
    else if ((e = getenv("RECOMP_GPU_SHADER_SYNC")) != NULL && e[0] == '1')
        s_psv_mode = 2;
    s_psv_log = (e = getenv("RECOMP_GPU_SHADER_LOG")) != NULL && e[0] == '1';
    s_psv_check = (e = getenv("RECOMP_GPU_SHADER_CHECK")) != NULL && e[0] == '1';
    s_hlsl_hash = hash_bytes((const uint8_t *)s_hlsl, sizeof s_hlsl - 1) ^ PS_CACHE_VERSION;
    if ((e = getenv("RECOMP_GPU_SHADER_CACHE")) != NULL && e[0] && strcmp(e, "0") != 0
        && strlen(e) < sizeof s_psv_dir) {
        DWORD a;
        CreateDirectoryA(e, NULL);
        a = GetFileAttributesA(e);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY))
            strcpy(s_psv_dir, e);
        else
            fprintf(stderr, "  [GPU-D3D11] shader cache %s unusable; not caching\n", e);
    }
    vsh_init();
    /* The thread also compiles vertex shaders, so it runs with the uber
     * pixel shader too; only SHADER_SYNC compiles on the draw. */
    if (s_psv_mode != 2) {
        InitializeCriticalSection(&s_psq_lock);
        InitializeConditionVariable(&s_psq_cv);
        s_psq_thread = CreateThread(NULL, 0, ps_worker, NULL, 0, NULL);
        if (s_psq_thread)
            SetThreadPriority(s_psq_thread, THREAD_PRIORITY_BELOW_NORMAL);
        else if (s_psv_mode == 1)
            s_psv_mode = 2;
    }
    fprintf(stderr, "  [GPU-D3D11] pixel shaders: %s%s%s\n",
            s_psv_mode == 0 ? "uber shader only"
            : s_psv_mode == 1 ? "specialised, compiled in the background"
            : "specialised, compiled on the draw",
            s_psv_dir[0] ? ", cache " : "", s_psv_dir);
}

/* The pixel shader for this draw: its variant if ready, else the uber
 * shader. *out_v gets the variant when it is the one returned. */
static ID3D11PixelShader *ps_for(const DrawCB *cb, PsVariant **out_v)
{
    PsKey k;
    uint64_t h;
    uint32_t i, probe;

    *out_v = NULL;
    if (!s_psv_mode)
        return s_ps;
    ps_key(cb, &k);
    h = hash_bytes((const uint8_t *)&k, sizeof k);
    for (i = (uint32_t)h & (PS_SLOTS - 1), probe = 0; probe < PS_SLOTS;
         i = (i + 1) & (PS_SLOTS - 1), probe++) {
        PsVariant *v = &s_psv[i];
        LONG st = v->state;
        if (st == PS_EMPTY) {
            v->key = k;
            v->hash = h;
            v->state = PS_PENDING;
            if (s_psv_mode == 2) {
                ps_build(v);
            } else {
                EnterCriticalSection(&s_psq_lock);
                s_psq[s_psq_tail++ % PSQ_SIZE] = i;
                LeaveCriticalSection(&s_psq_lock);
                WakeConditionVariable(&s_psq_cv);
            }
            st = v->state;
        } else if (v->hash != h || memcmp(&v->key, &k, sizeof k) != 0) {
            continue;
        }
        if (st != PS_READY)
            return s_ps;
        *out_v = v;
        return v->ps;
    }
    return s_ps;                       /* table full */
}

/* RECOMP_GPU_SHADER_CHECK: the batch's pixels from the uber shader and from
 * its variant, unblended into float targets, read back and compared. Pixels
 * neither shader writes keep the clear value, so a discard taken by one
 * shader only counts as a difference. The caller's draw state is replaced. */
static void ps_check(PsVariant *v, const Rt *rt, const Nv2aBatch *b)
{
    static ID3D11Texture2D *tex[2], *stage[2];
    static ID3D11RenderTargetView *rtv[2];
    static uint32_t cw, ch;
    static const float sentinel[4] = { -7.0f, -7.0f, -7.0f, -7.0f };
    uint32_t w = rt->w * s_sx, h = rt->h * s_sy, x, y, bad = 0, written = 0, k;
    D3D11_MAPPED_SUBRESOURCE ma, mb;
    float worst = 0.0f;
    int i;

    if (cw != w || ch != h) {
        D3D11_TEXTURE2D_DESC td;
        for (i = 0; i < 2; i++) {
            if (rtv[i]) ID3D11RenderTargetView_Release(rtv[i]);
            if (tex[i]) ID3D11Texture2D_Release(tex[i]);
            if (stage[i]) ID3D11Texture2D_Release(stage[i]);
            rtv[i] = NULL; tex[i] = stage[i] = NULL;
        }
        cw = ch = 0;
        memset(&td, 0, sizeof td);
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        for (i = 0; i < 2; i++) {
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            td.CPUAccessFlags = 0;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex[i]))
                || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)tex[i],
                                                              NULL, &rtv[i])))
                return;
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stage[i])))
                return;
        }
        cw = w; ch = h;
    }
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_opaque, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
    for (i = 0; i < 2; i++) {
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv[i], sentinel);
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv[i], NULL);
        ID3D11DeviceContext_PSSetShader(s_ctx, i ? v->ps : s_ps, NULL, 0);
        upload_and_draw(b->vertices, b->count);
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage[i],
                                         (ID3D11Resource *)tex[i]);
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage[0], 0, D3D11_MAP_READ, 0, &ma)))
        return;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage[1], 0, D3D11_MAP_READ, 0, &mb))) {
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage[0], 0);
        return;
    }
    for (y = 0; y < h; y++) {
        const float *pa = (const float *)((const uint8_t *)ma.pData + (size_t)y * ma.RowPitch);
        const float *pb = (const float *)((const uint8_t *)mb.pData + (size_t)y * mb.RowPitch);
        for (x = 0; x < w * 4; x += 4) {
            float d = 0.0f;
            if (pa[x] == -7.0f && pb[x] == -7.0f)
                continue;
            written++;
            for (k = 0; k < 4; k++) {
                float e = pa[x + k] - pb[x + k];
                if (e < 0) e = -e;
                if (e > d) d = e;
            }
            if (d > worst) worst = d;
            if (d > 0.5f / 255.0f) bad++;
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage[1], 0);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage[0], 0);
    v->checked_px += written;
    /* One line per variant once it is done, and one per batch that differs. */
    if (!bad && v->checks < 40 && v->checked_px < 50000 && !s_psv_log)
        return;
    fprintf(stderr, "  [GPU-D3D11] check %016llx: %s, %u of %u pixels differ, worst %.6f"
            " (%u batches, %u pixels checked)\n", (unsigned long long)v->hash,
            bad ? "MISMATCH" : "ok", bad, written, worst, v->checks, v->checked_px);
}

/* ── Vertex programs on the GPU ────────────────────────────────────────────
 *
 * The executor runs each batch's vertex program on the CPU, clips and sets
 * up triangles, and sends three full vertices per triangle: in JSRF's levels
 * that is most of the executor thread, which is the emulated GPU and what
 * the title's frame waits on. For a back end that says program_ready() the
 * executor instead sends the guest's own vertex bytes, the triangle list's
 * indices and c[], and the program runs here, translated to HLSL
 * (nv2a_vsh_hlsl.c) -- one vertex shader per program and input formats,
 * compiled on the pixel-shader thread and kept in the shader cache. A batch
 * whose shader is not ready yet is transformed by the executor as before.
 *
 *   RECOMP_GPU_VSH=0        transform on the CPU, as before
 *   RECOMP_GPU_VSH_CHECK=1  the executor compares the GPU's vertices with
 *                           its own for sampled batches (nv2a_pb_exec.c)
 *   RECOMP_GPU_VSH_LOG=1    log each new vertex shader
 */
#define VS_FILE_MAGIC 0x5356324Eu   /* "NV2S" */
#define VS_RAW_BYTES  (32u << 20)    /* guest vertex bytes, a ring */
#define VS_IB_BYTES   (8u << 20)     /* indices, a ring */
#define VS_CHECK_MAX  1024u          /* vertices per program_check */
#define NV2A_VSH_CONSTANTS_BYTES (192u * 16u)   /* c[0..191] */

typedef struct {
    uint32_t n;                          /* instructions; words past it are 0 */
    uint32_t ffp;                        /* nv2a_vsh_hlsl's `ffp` */
    uint32_t attr[16];                   /* nv2a_vsh_hlsl.h attribute keys */
    uint32_t words[NV2A_VSH_MAX_INSNS][4];
} VsKey;

typedef struct {
    VsKey key;
    uint64_t hash;
    volatile LONG state;                 /* PS_EMPTY .. PS_FAILED */
    ID3D11VertexShader   *vs;
    ID3D11VertexShader   *vs_check;      /* RECOMP_GPU_VSH_CHECK only */
    ID3D11GeometryShader *so;            /* vs_check's outputs to s_so */
} VsVariant;

static VsVariant   *s_vsv;               /* VS_SLOTS, allocated with the device */
static int          s_vsh_mode;          /* 0 off, 1 on, 2 on and checking */
static int          s_vsh_log;
static ID3D11Buffer *s_vraw, *s_vib, *s_cb_vshc, *s_cb_vshd, *s_cb_ffp, *s_so, *s_so_stage;
static ID3D11ShaderResourceView *s_vraw_srv;
static uint32_t     s_vraw_pos = VS_RAW_BYTES, s_vib_pos = VS_IB_BYTES;
static VsVariant   *s_vs_cur;            /* program_ready's yes, for its draw */
static volatile LONG s_vsv_built, s_vsv_loaded, s_vsv_failed;

/* Mirrors cbuffer Ffp (nv2a_vsh_hlsl.h). */
typedef struct {
    float    m[16], mv[16];
    float    amb[4];
    uint32_t l[4];
    float    la[8][4], ld[8][4], dir[8][4], pos[8][4], att[8][4];
} FfpCB;

/* Mirrors cbuffer VshD (nv2a_vsh_hlsl.h). */
typedef struct {
    uint32_t at[16][4];
    float    imm[16][4];
    float    aa[4];
    float    fog[4];
    uint32_t fogm[4];
} VshDCB;

static void vsh_init(void)
{
    const char *e = getenv("RECOMP_GPU_VSH");
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt;

    s_vsh_mode = !(e && e[0] == '0');
    if (s_vsh_mode && (e = getenv("RECOMP_GPU_VSH_CHECK")) != NULL && e[0] == '1')
        s_vsh_mode = 2;
    s_vsh_log = (e = getenv("RECOMP_GPU_VSH_LOG")) != NULL && e[0] == '1';
    /* The vertex bytes go into a dynamic buffer read through an SRV, a
     * batch at a time behind the GPU: that needs NO_OVERWRITE on it. */
    memset(&opt, 0, sizeof opt);
    if (s_vsh_mode
        && (FAILED(ID3D11Device_CheckFeatureSupport(s_dev, D3D11_FEATURE_D3D11_OPTIONS,
                                                    &opt, sizeof opt))
            || !opt.MapNoOverwriteOnDynamicBufferSRV)) {
        fprintf(stderr, "  [GPU-D3D11] no NO_OVERWRITE on buffer SRVs: vertex"
                        " programs stay on the CPU\n");
        s_vsh_mode = 0;
    }
    if (s_vsh_mode && !(s_vsv = (VsVariant *)calloc(VS_SLOTS, sizeof *s_vsv)))
        s_vsh_mode = 0;
    if (s_vsh_mode) {
        D3D11_BUFFER_DESC d;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;

        memset(&d, 0, sizeof d);
        d.ByteWidth = VS_RAW_BYTES;
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        memset(&sv, 0, sizeof sv);
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx.NumElements = VS_RAW_BYTES / 4;
        sv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, &s_vraw))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_vraw,
                                                            &sv, &s_vraw_srv))
            || !make_buffer(VS_IB_BYTES, D3D11_BIND_INDEX_BUFFER, &s_vib)
            || !make_buffer(NV2A_VSH_CONSTANTS_BYTES, D3D11_BIND_CONSTANT_BUFFER, &s_cb_vshc)
            || !make_buffer(sizeof(VshDCB), D3D11_BIND_CONSTANT_BUFFER, &s_cb_vshd)
            || !make_buffer(sizeof(FfpCB), D3D11_BIND_CONSTANT_BUFFER, &s_cb_ffp)) {
            d3d_log("vertex program buffers", E_FAIL);
            s_vsh_mode = 0;
        }
    }
    if (s_vsh_mode == 2) {
        D3D11_BUFFER_DESC d;
        memset(&d, 0, sizeof d);
        d.ByteWidth = VS_CHECK_MAX * 8 * 16;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, &s_so)))
            s_vsh_mode = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (s_vsh_mode == 2
            && FAILED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, &s_so_stage)))
            s_vsh_mode = 1;
    }
    fprintf(stderr, "  [GPU-D3D11] vertex programs: %s\n",
            s_vsh_mode == 0 ? "on the CPU (executor)"
            : s_vsh_mode == 1 ? "on the GPU" : "on the GPU, checked against the CPU");
}

static uint32_t vsh_attr_key(const Nv2aVshAttr *a)
{
    uint32_t k = NV2A_VSH_KEY_USED | (a->mode & 3u);

    if (a->mode == 1)
        k |= (a->type & 15u) << 4 | (a->size & 15u) << 8
           | (((a->offset | a->stride) & 3u) == 0 ? 1u : 0u) << 12;
    return k;
}

/* Key bytes that matter: the header and the program's own words. */
static size_t vs_key(const Nv2aVshBatch *vb, VsKey *k)
{
    uint32_t i;

    memset(k, 0, offsetof(VsKey, words));
    k->n = vb->ffp ? 0 : vb->length;
    if (vb->ffp)
        k->ffp = NV2A_VSH_FFP | (vb->ffp->lit ? NV2A_VSH_FFP_LIT : 0u);
    for (i = 0; i < 16; i++)
        if (vb->inputs >> i & 1)
            k->attr[i] = vsh_attr_key(&vb->attr[i]);
    if (k->n)
        memcpy(k->words, vb->program, (size_t)k->n * sizeof k->words[0]);
    return offsetof(VsKey, words) + (size_t)k->n * sizeof k->words[0];
}

static size_t vs_key_len(const VsKey *k)
{
    return offsetof(VsKey, words) + (size_t)k->n * sizeof k->words[0];
}

typedef struct {
    uint32_t magic, version, keylen, size;
} VsFileHeader;

static void vs_path(const VsVariant *v, char *path, size_t cap)
{
    snprintf(path, cap, "%s\\%016llx.nv2avs", s_psv_dir,
             (unsigned long long)(v->hash ^ (0x9E3779B97F4A7C15ull * NV2A_VSH_HLSL_VERSION)));
}

/* The drawing shader's code from the disk cache (the check pair is never
 * stored). Returns a malloc'd copy and its size, or NULL. */
static void *vs_load(const VsVariant *v, uint32_t *size)
{
    char path[MAX_PATH + 32];
    VsFileHeader h;
    void *code = NULL, *key = NULL;
    size_t kl = vs_key_len(&v->key);
    FILE *f;

    vs_path(v, path, sizeof path);
    if (!(f = fopen(path, "rb")))
        return NULL;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == VS_FILE_MAGIC
        && h.version == NV2A_VSH_HLSL_VERSION && h.keylen == kl
        && h.size && h.size < (1u << 20) && (key = malloc(kl)) != NULL
        && fread(key, kl, 1, f) == 1 && memcmp(key, &v->key, kl) == 0
        && (code = malloc(h.size)) != NULL && fread(code, h.size, 1, f) != 1) {
        free(code);
        code = NULL;
    }
    free(key);
    fclose(f);
    if (code)
        *size = h.size;
    return code;
}

static void vs_store(const VsVariant *v, ID3DBlob *code)
{
    char path[MAX_PATH + 32], tmp[MAX_PATH + 48];
    VsFileHeader h;
    FILE *f;
    int ok;

    vs_path(v, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
    h.magic = VS_FILE_MAGIC;
    h.version = NV2A_VSH_HLSL_VERSION;
    h.keylen = (uint32_t)vs_key_len(&v->key);
    h.size = (uint32_t)ID3D10Blob_GetBufferSize(code);
    if (!(f = fopen(tmp, "wb")))
        return;
    ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(&v->key, h.keylen, 1, f) == 1
      && fwrite(ID3D10Blob_GetBufferPointer(code), h.size, 1, f) == 1;
    fclose(f);
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
        DeleteFileA(tmp);
}

/* IEEE strictness: the translation relies on inf (RCP of 0, W of a
 * pre-transformed vertex) and NaN behaving as on the CPU. */
#define VS_COMPILE_FLAGS D3DCOMPILE_IEEE_STRICTNESS

static void vs_build(uint32_t slot)
{
    VsVariant *v = &s_vsv[slot];
    ID3D11VertexShader *vs = NULL;
    LARGE_INTEGER t0, t1, fq;
    size_t cap = 256u << 10, len = 0;
    char *src = NULL;
    void *disk;
    uint32_t disk_size = 0;
    int from_disk = 0;

    QueryPerformanceCounter(&t0);
    if (s_psv_dir[0] && s_vsh_mode == 1 && (disk = vs_load(v, &disk_size)) != NULL) {
        if (SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, disk, disk_size, NULL, &vs)))
            from_disk = 1;
        else
            vs = NULL;
        free(disk);
    }
    if (!vs && (src = (char *)malloc(cap)) != NULL
        && (len = nv2a_vsh_hlsl((const uint32_t (*)[4])v->key.words, v->key.n,
                                v->key.attr, v->key.ffp, src, cap)) != 0) {
        ID3DBlob *code = compile_src_flags(src, len, "vs", "vs_5_0", VS_COMPILE_FLAGS);
        if (code) {
            if (FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                                       ID3D10Blob_GetBufferSize(code),
                                                       NULL, &vs)))
                vs = NULL;
            else if (s_psv_dir[0])
                vs_store(v, code);
            ID3D10Blob_Release(code);
        }
    }
    if (vs && s_vsh_mode == 2 && src && len) {
        /* The check pair: vs_check, and a geometry shader made from it that
         * streams its outputs out (eight float4 per vertex). */
        ID3DBlob *code = compile_src_flags(src, len, "vs_check", "vs_5_0", VS_COMPILE_FLAGS);
        static const D3D11_SO_DECLARATION_ENTRY decl[8] = {
            {0, "TEXCOORD", 0, 0, 4, 0}, {0, "TEXCOORD", 1, 0, 4, 0},
            {0, "TEXCOORD", 2, 0, 4, 0}, {0, "TEXCOORD", 3, 0, 4, 0},
            {0, "TEXCOORD", 4, 0, 4, 0}, {0, "TEXCOORD", 5, 0, 4, 0},
            {0, "TEXCOORD", 6, 0, 4, 0}, {0, "TEXCOORD", 7, 0, 4, 0},
        };
        UINT stride = 8 * 16;
        if (code) {
            const void *p = ID3D10Blob_GetBufferPointer(code);
            SIZE_T n = ID3D10Blob_GetBufferSize(code);
            if (FAILED(ID3D11Device_CreateVertexShader(s_dev, p, n, NULL, &v->vs_check))
                || FAILED(ID3D11Device_CreateGeometryShaderWithStreamOutput(
                       s_dev, p, n, decl, 8, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM,
                       NULL, &v->so)))
                fprintf(stderr, "  [GPU-D3D11] vertex shader %016llx: no check shader\n",
                        (unsigned long long)v->hash);
            ID3D10Blob_Release(code);
        }
    }
    if (from_disk)
        InterlockedIncrement(&s_vsv_loaded);
    else if (vs)
        InterlockedIncrement(&s_vsv_built);
    else
        InterlockedIncrement(&s_vsv_failed);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    if (s_vsh_log || !vs)
        fprintf(stderr, "  [GPU-D3D11] vertex shader %016llx (%s%u instructions) %s in %.1f ms"
                " (%ld compiled, %ld from disk, %ld failed)\n",
                (unsigned long long)v->hash, v->key.ffp ? "fixed function, " : "", v->key.n,
                vs ? "ready" : len ? "FAILED, CPU transform kept"
                             : "too long, CPU transform kept",
                (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart,
                s_vsv_built, s_vsv_loaded, s_vsv_failed);
    free(src);
    v->vs = vs;
    InterlockedExchange(&v->state, vs ? PS_READY : PS_FAILED);
}

/* Bytes of guest vertex data the batch uploads, each array padded as
 * vsh_bind_inputs lays it out. */
static uint64_t vsh_bytes(const Nv2aVshBatch *vb)
{
    uint64_t total = 0;
    uint32_t i;

    for (i = 0; i < 16; i++)
        if ((vb->inputs >> i & 1) && vb->attr[i].mode == 1)
            total += ((uint64_t)vb->attr[i].bytes + 6 + 8 + 15) & ~(uint64_t)15;
    return total;
}

static int be_program_ready(const Nv2aVshBatch *vb)
{
    static VsKey k;                      /* 2 KB: kept off the stack */
    size_t kl;
    uint64_t h;
    uint32_t i, probe;

    s_vs_cur = NULL;
    if (!ensure_device() || !s_vsh_mode)
        return 0;
    if ((!vb->ffp && (!vb->length || vb->length > NV2A_VSH_MAX_INSNS)) || !vb->index_count
        || (uint64_t)vb->index_count * 4 > VS_IB_BYTES / 2
        || vsh_bytes(vb) > VS_RAW_BYTES / 2)
        return 0;
    kl = vs_key(vb, &k);
    h = hash_bytes((const uint8_t *)&k, kl);
    for (i = (uint32_t)h & (VS_SLOTS - 1), probe = 0; probe < VS_SLOTS;
         i = (i + 1) & (VS_SLOTS - 1), probe++) {
        VsVariant *v = &s_vsv[i];
        LONG st = v->state;
        if (st == PS_EMPTY) {
            memcpy(&v->key, &k, sizeof k);
            v->hash = h;
            v->state = PS_PENDING;
            if (!s_psq_thread) {
                vs_build(i);
            } else {
                EnterCriticalSection(&s_psq_lock);
                s_psq[s_psq_tail++ % PSQ_SIZE] = i | 0x80000000u;
                LeaveCriticalSection(&s_psq_lock);
                WakeConditionVariable(&s_psq_cv);
            }
            st = v->state;
        } else if (v->hash != h || v->key.n != k.n || memcmp(&v->key, &k, kl) != 0) {
            continue;
        }
        if (st != PS_READY)
            return 0;
        s_vs_cur = v;
        return 1;
    }
    return 0;                            /* table full */
}

/* c[], the guest's vertex bytes and the per-batch values, bound for the
 * vertex shader. */
static int vsh_bind_inputs(const Nv2aVshBatch *vb)
{
    D3D11_MAPPED_SUBRESOURCE ms;
    VshDCB d;
    ID3D11Buffer *cbs[3];
    uint64_t total = vsh_bytes(vb);
    uint32_t i;

    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_vshc, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &ms)))
        return 0;
    memcpy(ms.pData, vb->constants, NV2A_VSH_CONSTANTS_BYTES);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_vshc, 0);

    memset(&d, 0, sizeof d);
    if (total) {
        D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
        uint8_t *dst;

        if (s_vraw_pos + total > VS_RAW_BYTES) {
            mode = D3D11_MAP_WRITE_DISCARD;
            s_vraw_pos = 0;
        }
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vraw, 0, mode, 0, &ms)))
            return 0;
        dst = (uint8_t *)ms.pData;
        for (i = 0; i < 16; i++) {
            const Nv2aVshAttr *a = &vb->attr[i];
            uint32_t mis, len;
            if (!(vb->inputs >> i & 1) || a->mode != 1)
                continue;
            /* From the dword the first element starts in, so an element sits
             * at the same place within its dword as in guest memory. */
            mis = (uint32_t)((uintptr_t)a->data & 3u);
            len = (a->bytes + mis + 3u) & ~3u;
            memcpy(dst + s_vraw_pos, a->data - mis, len);
            /* Element `first` is at s_vraw_pos + mis; element id at that
             * + (id - first) * stride, which wraps correctly in uint. */
            d.at[i][0] = s_vraw_pos + mis - a->stride * vb->first;
            d.at[i][1] = a->stride;
            s_vraw_pos += (len + 8u + 15u) & ~15u;
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vraw, 0);
    }
    for (i = 0; i < 16; i++)
        if ((vb->inputs >> i & 1) && vb->attr[i].mode == 2)
            memcpy(d.imm[i], vb->attr[i].value, sizeof d.imm[i]);
    d.aa[0] = vb->aa_sx;
    d.aa[1] = vb->aa_sy;
    d.aa[2] = vb->clip_near_z ? 1.0f : 0.0f;
    d.fog[0] = vb->fog_param[0];
    d.fog[1] = vb->fog_param[1];
    d.fogm[0] = vb->fog_enable;
    d.fogm[1] = vb->fog_mode;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_vshd, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &ms)))
        return 0;
    memcpy(ms.pData, &d, sizeof d);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_vshd, 0);

    if (vb->ffp) {
        const Nv2aFfpState *f = vb->ffp;
        FfpCB c;
        memset(&c, 0, sizeof c);
        memcpy(c.m, f->composite, sizeof c.m);
        memcpy(c.mv, f->modelview, sizeof c.mv);
        memcpy(c.amb, f->scene_ambient, 3 * sizeof(float));
        c.amb[3] = f->material_alpha;
        c.l[0] = f->light_mask;
        c.l[1] = f->color_material;
        c.l[2] = f->flip_normals;
        for (i = 0; i < 8; i++) {
            memcpy(c.la[i], f->light[i].ambient, 3 * sizeof(float));
            memcpy(c.ld[i], f->light[i].diffuse, 3 * sizeof(float));
            memcpy(c.dir[i], f->light[i].direction, 3 * sizeof(float));
            memcpy(c.pos[i], f->light[i].position, 3 * sizeof(float));
            c.pos[i][3] = f->light[i].range;
            memcpy(c.att[i], f->light[i].attenuation, 3 * sizeof(float));
        }
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_ffp, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &ms)))
            return 0;
        memcpy(ms.pData, &c, sizeof c);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_ffp, 0);
    }
    cbs[0] = s_cb_vshc;
    cbs[1] = s_cb_vshd;
    cbs[2] = s_cb_ffp;
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 2, 3, cbs);
    ID3D11DeviceContext_VSSetShaderResources(s_ctx, 8, 1, &s_vraw_srv);
    return 1;
}

static int vsh_indices(const uint32_t *idx, uint32_t n)
{
    D3D11_MAPPED_SUBRESOURCE ms;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    uint32_t bytes = n * 4u;

    if (s_vib_pos + bytes > VS_IB_BYTES) {
        mode = D3D11_MAP_WRITE_DISCARD;
        s_vib_pos = 0;
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vib, 0, mode, 0, &ms)))
        return 0;
    memcpy((uint8_t *)ms.pData + s_vib_pos, idx, bytes);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vib, 0);
    ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_vib, DXGI_FORMAT_R32_UINT, s_vib_pos);
    s_vib_pos += (bytes + 15u) & ~15u;
    return 1;
}

static void vsh_draw(const Nv2aVshBatch *vb)
{
    if (!vsh_bind_inputs(vb) || !vsh_indices(vb->indices, vb->index_count))
        return;
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_DrawIndexed(s_ctx, vb->index_count, 0, 0);
}

static int be_program_check(const Nv2aVshBatch *vb, const uint32_t *idx,
                            uint32_t n, float (*out)[8][4])
{
    VsVariant *v = s_vs_cur;
    D3D11_MAPPED_SUBRESOURCE ms;
    UINT zero = 0;
    ID3D11Buffer *none = NULL;
    int ok = 0;

    if (!v || !v->so || !v->vs_check || !n || n > VS_CHECK_MAX)
        return 0;
    if (!vsh_bind_inputs(vb) || !vsh_indices(idx, n))
        return 0;
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, v->vs_check, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_GSSetShader(s_ctx, v->so, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, NULL, NULL, 0);
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &s_so, &zero);
    ID3D11DeviceContext_DrawIndexed(s_ctx, n, 0, 0);
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &none, &zero);
    ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_so_stage,
                                     (ID3D11Resource *)s_so);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_so_stage, 0,
                                          D3D11_MAP_READ, 0, &ms))) {
        memcpy(out, ms.pData, (size_t)n * sizeof *out);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_so_stage, 0);
        ok = 1;
    }
    return ok;
}

/* RECOMP_GPU_SHOT_LOG=1: the frame a RECOMP_GPU_SHOT screenshot shows also
 * has its draws logged, one line each: the surface, vertex count, screen
 * box (CPU-transformed batches) and per texture stage its shape, wrap
 * modes, filter and the batch's coordinate range in texels. */
static int s_shot_armed, s_shot_log;
/* RECOMP_GPU_REPLAY_LOG=1: every frame's draw lines are kept with the
 * replay frames (RECOMP_GPU_REPLAY) and F9 writes them beside each image. */
static int    s_replay_log;
static char  *s_rlog[120];
static size_t s_rlog_len[120], s_rlog_cap[120];
static int    s_rlog_cur;

static void rlog_append(const char *line)
{
    size_t n = strlen(line), need = s_rlog_len[s_rlog_cur] + n + 2;
    char *p;
    if (need > s_rlog_cap[s_rlog_cur]) {
        size_t cap = need * 2 > 65536 ? need * 2 : 65536;
        if ((p = (char *)realloc(s_rlog[s_rlog_cur], cap)) == NULL)
            return;
        s_rlog[s_rlog_cur] = p;
        s_rlog_cap[s_rlog_cur] = cap;
    }
    p = s_rlog[s_rlog_cur] + s_rlog_len[s_rlog_cur];
    memcpy(p, line, n);
    p[n] = '\n';
    p[n + 1] = 0;
    s_rlog_len[s_rlog_cur] += n + 1;
}

/* RECOMP_GPU_REPLAY_LOG=2 also keeps every CPU-transformed draw's vertices,
 * written beside the image as <name>.bin: per draw a header of 24 uint32 --
 * 0x57415244 ("DRAW"), its index in the frame, vertex count, mode, blend,
 * depth test, func, write, cull enable, cull face, front face, alpha test,
 * func, ref, stage 0's texture offset, colour mask, stages 0-3's texture
 * offsets, the combiner's stage program, 3 zero -- then per vertex 29
 * floats: x, y, z, rhw (surface pixels, as drawn), stages 0-3's s, t, r, q,
 * d0 and d1 (r, g, b, a) and fog. F9 also writes every texture drawn in the
 * last frames as tex_<offset>_<w>x<h>.png (level 0, as uploaded). */
static char  *s_rbin[120];
static size_t s_rbin_len[120], s_rbin_cap[120];
static uint32_t s_rbin_draw;

static void rbin_put(const void *data, size_t n)
{
    size_t need = s_rbin_len[s_rlog_cur] + n;
    char *p;
    if (need > s_rbin_cap[s_rlog_cur]) {
        size_t cap = need * 2 > (1u << 20) ? need * 2 : (1u << 20);
        if ((p = (char *)realloc(s_rbin[s_rlog_cur], cap)) == NULL)
            return;
        s_rbin[s_rlog_cur] = p;
        s_rbin_cap[s_rlog_cur] = cap;
    }
    memcpy(s_rbin[s_rlog_cur] + s_rbin_len[s_rlog_cur], data, n);
    s_rbin_len[s_rlog_cur] += n;
}

static void rbin_draw(const Nv2aBatch *b, int mode)
{
    const Nv2aRenderState *rs = b->state;
    const Nv2aTexture *t0 = mode == 2 ? b->stages[0] : b->texture;
    uint32_t h[24], i;
    h[0] = 0x57415244u; h[1] = s_rbin_draw++; h[2] = b->vertices ? b->count : 0;
    h[3] = (uint32_t)mode; h[4] = rs->blend_enable; h[5] = rs->depth_test_enable;
    h[6] = rs->depth_func; h[7] = rs->depth_write; h[8] = rs->cull_enable;
    h[9] = rs->cull_face; h[10] = rs->front_face; h[11] = rs->alpha_test_enable;
    h[12] = rs->alpha_func; h[13] = rs->alpha_ref; h[14] = t0 ? t0->offset : 0;
    h[15] = rs->color_mask;
    for (i = 0; i < 4; i++)
        h[16 + i] = mode == 2 && b->stages[i] ? b->stages[i]->offset : 0;
    h[20] = mode == 2 ? b->combiner->stage_program : 0;
    h[21] = h[22] = h[23] = 0;
    rbin_put(h, sizeof h);
    for (i = 0; i < h[2]; i++) {
        const Nv2aVertex *v = &b->vertices[i];
        float f[29];
        f[0] = v->x; f[1] = v->y; f[2] = v->z; f[3] = v->rhw;
        memcpy(f + 4, v->tex, sizeof v->tex);
        if (mode != 2) {
            f[4] = v->u; f[5] = v->v; f[6] = 0.0f; f[7] = 1.0f;
        }
        memcpy(f + 20, v->d0, sizeof v->d0);
        memcpy(f + 24, v->d1, sizeof v->d1);
        f[28] = v->fog;
        rbin_put(f, sizeof f);
    }
}

/* Hor+ widescreen (RECOMP_VIDEO_HOR_PLUS=1 with RECOMP_VIDEO_WIDESCREEN=1),
 * for a title that draws a 4:3 picture and whose camera the title's own
 * patches widen (JSRF: jsrf_overrides.c). Every draw into a 4:3 surface is
 * pressed to 3/4 of its width about the centre; the 16:9 present stretches
 * it back. 3D then shows the wider view the camera now projects past the
 * old edges, and 2D keeps its shape in the middle, as a 4:3 HUD in a 16:9
 * frame. */
static int s_hor_plus;

static int hor_plus_squeeze(const Rt *rt, const Nv2aBatch *b)
{
    float x0 = 1e30f, x1 = -1e30f;
    uint32_t i;

    if (!s_hor_plus || !rt->region_w || !rt->region_h)
        return 0;
    /* 4:3 surfaces only: render-to-texture targets keep their mapping,
     * unless the title shows one across the screen (hp_mark_sources). */
    if (!rt->hp_screen
        && (uint64_t)rt->region_w * rt->aa_sy * 3u != (uint64_t)rt->region_h * rt->aa_sx * 4u)
        return 0;
    /* A quad across the whole width -- a fade, a tint, a copy of the frame
     * -- stays across the whole (16:9) width. Such a quad is flat on the
     * screen: in front of the eye, the same w at every corner. 3D geometry
     * next to the camera can also reach past both edges, but with w varying
     * across it (or corners behind the eye): left unpressed it was drawn in
     * the wrong place, and JSRF's arcade floor strips came and went as the
     * camera moved (black where they belonged, the floor shifting and
     * stretching). */
    if (b->program) {
        float w0 = b->program->box_w[0], w1 = b->program->box_w[1];
        if (!b->program->has_box || !(w0 > 0.0f) || w1 - w0 > w0 * 1e-3f)
            return 1;
        x0 = b->program->box[0];
        x1 = b->program->box[2];
    } else if (b->vertices && b->count <= NV2A_VSH_BOX_MAX) {
        float r0 = 1e30f, r1 = -1e30f;
        for (i = 0; i < b->count; i++) {
            if (b->vertices[i].x < x0) x0 = b->vertices[i].x;
            if (b->vertices[i].x > x1) x1 = b->vertices[i].x;
            if (b->vertices[i].rhw < r0) r0 = b->vertices[i].rhw;
            if (b->vertices[i].rhw > r1) r1 = b->vertices[i].rhw;
        }
        if (!(r0 > 0.0f) || r1 - r0 > r0 * 1e-3f)
            return 1;
    } else {
        return 1;
    }
    return !(x0 <= 1.0f && x1 >= (float)rt->region_w - 1.0f);
}

/* A pressed flat draw that spans the whole height -- a curtain, a wipe, a
 * column of a title-screen pattern -- is screen furniture as much as the
 * full-width quad above, but narrow. On the console nothing of it showed
 * past the 4:3 frame; under Hor+ the parts placed past the edges (JSRF's
 * title stripes, parked off screen at guest x -300 and 700+) showed as dark
 * bars in the side areas. Such a draw gets the 4:3 frame as its scissor
 * (window_clip). Flat and small as the full-width test reads it: one w (rhw)
 * at every corner, at most NV2A_VSH_BOX_MAX vertices. 3D next to the camera
 * that reaches past the top and bottom has w varying across it.
 * RECOMP_VIDEO_HOR_PLUS_FRAME=0 turns this off; a title patch can also turn
 * it on only where it knows such draws are furniture (nv2a_d3d11.h). */
static int s_hp_frame = 1;            /* the switch */
static volatile LONG s_hp_frame_on = 1;   /* nv2a_d3d11_hor_plus_frame */

void nv2a_d3d11_hor_plus_frame(int on)
{
    InterlockedExchange(&s_hp_frame_on, on ? 1 : 0);
}

static int hor_plus_frame_only(const Rt *rt, const Nv2aBatch *b, int squeezed)
{
    float y0 = 1e30f, y1 = -1e30f;
    uint32_t i;

    if (!squeezed || !s_hp_frame || !s_hp_frame_on)
        return 0;
    if (b->program) {
        float w0 = b->program->box_w[0], w1 = b->program->box_w[1];
        if (!b->program->has_box || !(w0 > 0.0f) || w1 - w0 > w0 * 1e-3f)
            return 0;
        y0 = b->program->box[1];
        y1 = b->program->box[3];
    } else if (b->vertices && b->count <= NV2A_VSH_BOX_MAX) {
        float r0 = 1e30f, r1 = -1e30f;
        for (i = 0; i < b->count; i++) {
            if (b->vertices[i].y < y0) y0 = b->vertices[i].y;
            if (b->vertices[i].y > y1) y1 = b->vertices[i].y;
            if (b->vertices[i].rhw < r0) r0 = b->vertices[i].rhw;
            if (b->vertices[i].rhw > r1) r1 = b->vertices[i].rhw;
        }
        if (!(r0 > 0.0f) || r1 - r0 > r0 * 1e-3f)
            return 0;
    } else {
        return 0;
    }
    return y0 <= 1.0f && y1 >= (float)rt->region_h - 1.0f;
}

/* A draw across the whole width of a screen-shaped target that samples a
 * render target shows that target's picture across the screen (JSRF's
 * boost draws the scene only into a square target and pastes it over the
 * frame). Under Hor+ the scene in it must be the widened one, so from then
 * on draws into it are pressed as draws into the screen are; left alone it
 * held the 4:3 view, stretched to 16:9 for as long as the effect lasted. */
static void hp_mark_sources(const Rt *rt, const Nv2aBatch *b, int squeezed)
{
    const Nv2aTexture *t;
    Rt *src;
    int st;

    if (!s_hor_plus || squeezed || !rt->region_w || !rt->region_h
        || (!rt->hp_screen
            && (uint64_t)rt->region_w * rt->aa_sy * 3u != (uint64_t)rt->region_h * rt->aa_sx * 4u))
        return;
    for (st = 0; st < 4; st++) {
        t = b->combiner ? b->stages[st] : (st == 0 ? b->texture : NULL);
        if (!t || t->cube || (src = rt_find(t->offset)) == NULL || src == rt)
            continue;
        if (!src->hp_screen && !hp_va_marked(src->va))
            s_hp_vas[s_hp_nvas++ % HP_VAS] = src->va;
        src->hp_screen = 1;
    }
}

/* The title's window clip (Nv2aRenderState.window_clip_*), as a scissor
 * inside the surface clip set_target set. Only an inclusive region 0 that
 * is smaller than the surface clip: titles keep one the size of the screen
 * the rest of the time (JSRF: 0..639 x 0..479), and under Hor+ that one
 * must not cut the widened view back to 4:3. A smaller one is pressed like
 * the draws it confines. RECOMP_GPU_WINDOW_CLIP=0 ignores it. */
static int s_window_clip = 1;
static void window_clip(const Nv2aRenderState *rs, const Nv2aSurface *s, const Rt *rt,
                        int squeezed, int frame)
{
    uint32_t x0 = rs->window_clip_h & 0xFFFu, x1 = (rs->window_clip_h >> 16) & 0xFFFu;
    uint32_t y0 = rs->window_clip_v & 0xFFFu, y1 = (rs->window_clip_v >> 16) & 0xFFFu;
    float fx0, fx1;
    D3D11_RECT sc;

    if (!s_window_clip || rs->window_clip_type != 0
        || (!rs->window_clip_h && !rs->window_clip_v) || x1 < x0 || y1 < y0) {
        if (!frame)
            return;
        /* hor_plus_frame_only: the whole 4:3 surface, pressed. */
        x0 = s->clip_x; x1 = s->clip_x + s->width - 1;
        y0 = s->clip_y; y1 = s->clip_y + s->height - 1;
    } else if (!frame && x0 <= s->clip_x && y0 <= s->clip_y
               && x1 + 1 >= s->clip_x + s->width && y1 + 1 >= s->clip_y + s->height) {
        return;
    }
    fx0 = (float)x0;
    fx1 = (float)(x1 + 1);
    /* Clamp to the surface clip before pressing: an oversized clip must end
     * at the edge of the 4:3 frame, not at the edge of the widened target. */
    if (fx0 < (float)s->clip_x) fx0 = (float)s->clip_x;
    if (fx1 > (float)(s->clip_x + s->width)) fx1 = (float)(s->clip_x + s->width);
    if (squeezed) {
        float c = (float)rt->region_w * 0.5f;
        fx0 = (fx0 - c) * 0.75f + c;
        fx1 = (fx1 - c) * 0.75f + c;
    }
    if (y0 < s->clip_y) y0 = s->clip_y;
    if (y1 + 1 > s->clip_y + s->height) y1 = s->clip_y + s->height - 1;
    sc.left = (LONG)(fx0 * s_sx + 0.5f);
    sc.right = (LONG)(fx1 * s_sx + 0.5f);
    sc.top = (LONG)(y0 * s_sy);
    sc.bottom = (LONG)((y1 + 1) * s_sy);
    if (sc.right < sc.left) sc.right = sc.left;
    if (sc.bottom < sc.top) sc.bottom = sc.top;
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
}

/* RECOMP_GPU_PICK=x,y[,w,h] (render-target pixels, as a RECOMP_GPU_SHOT image
 * counts them): with RECOMP_GPU_SHOT_LOG, every logged draw is first drawn
 * again into that one pixel with colour and depth writes off, counting the
 * samples it covers and the samples that pass the depth test as it stands
 * before the draw. Prints "[PICK] cover=c pass=p" after the draw's line, so
 * the draws that fight over a pixel can be read off. */
static int s_pick[4] = {-1, -1, 1, 1};   /* x, y, width, height */
static ID3D11Query *s_pick_q;
static UINT64 pick_count(const Nv2aBatch *b)
{
    UINT64 n = 0;
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_pick_q);
    if (b->program)
        vsh_draw(b->program);
    else
        upload_and_draw(b->vertices, b->count);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_pick_q);
    while (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_pick_q, &n, sizeof n, 0) == S_FALSE)
        ;
    return n;
}
static void pick_probe(const Nv2aBatch *b, const D3D11_BLEND_DESC *bd0,
                       const D3D11_DEPTH_STENCIL_DESC *dd0, UINT sref, const float bf[4],
                       Rt *rt, Zb *zb, const Nv2aSurface *s)
{
    D3D11_BLEND_DESC bd = *bd0;
    D3D11_DEPTH_STENCIL_DESC dd = *dd0;
    D3D11_QUERY_DESC qd;
    D3D11_RECT sc;
    UINT64 cover, pass;

    (void)zb; (void)s;
    if (!s_pick_q) {
        qd.Query = D3D11_QUERY_OCCLUSION; qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_pick_q)))
            return;
    }
    if ((UINT)s_pick[0] >= rt->w * s_sx || (UINT)s_pick[1] >= rt->h * s_sy)
        return;
    sc.left = s_pick[0]; sc.top = s_pick[1];
    sc.right = s_pick[0] + s_pick[2]; sc.bottom = s_pick[1] + s_pick[3];
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    bd.RenderTarget[0].RenderTargetWriteMask = 0;
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(&bd), bf, 0xFFFFFFFFu);
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.StencilWriteMask = 0;
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(&dd), sref);
    pass = pick_count(b);
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.StencilEnable = FALSE;
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(&dd), sref);
    cover = pick_count(b);
    /* Back to the draw's own state. */
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(bd0), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(dd0), sref);
    set_target(rt, zb, s->clip_x, s->clip_y, s->width, s->height);
    if (cover)
        fprintf(stderr, "  [PICK] cover=%llu pass=%llu z=%u/%X/%u st=%u f%X ref%u m%02X/%02X ops%X/%X/%X cm%X bl%X/%X/%X cull%u/%X\n",
                (unsigned long long)cover, (unsigned long long)pass,
                b->state->depth_test_enable, b->state->depth_func, b->state->depth_write,
                b->state->stencil_enable, b->state->stencil_func, b->state->stencil_ref,
                b->state->stencil_func_mask, b->state->stencil_write_mask,
                b->state->stencil_fail, b->state->stencil_zfail, b->state->stencil_zpass,
                b->state->color_mask, b->state->blend_src, b->state->blend_dst, b->state->blend_eq,
                b->state->cull_enable, b->state->cull_face);
}

static void draw_log(const Nv2aSurface *s, const Nv2aBatch *b, int mode, int sq)
{
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    char line[1024];
    int n, st;
    uint32_t i;

    n = snprintf(line, sizeof line, "  [DRAW] rt=%08X mode=%d n=%u%s blend=%u",
                 s->color_va, mode, b->count, b->program ? " vsh" : "",
                 b->state->blend_enable);
    n += snprintf(line + n, sizeof line - n, " clip=%ux%u@%u,%u%s", s->width, s->height,
                  s->clip_x, s->clip_y, sq ? " SQ" : "");
    if (b->program && b->program->has_box)
        n += snprintf(line + n, sizeof line - n, " box=[%.1f,%.1f]-[%.1f,%.1f] w=%g..%g",
                      b->program->box[0], b->program->box[1], b->program->box[2],
                      b->program->box[3], b->program->box_w[0], b->program->box_w[1]);
    if (b->state->window_clip_type
        || (b->state->window_clip_h & 0xFFFu) > s->clip_x
        || ((b->state->window_clip_h >> 16) & 0xFFFu) + 1 < s->clip_x + s->width
        || (b->state->window_clip_v & 0xFFFu) > s->clip_y
        || ((b->state->window_clip_v >> 16) & 0xFFFu) + 1 < s->clip_y + s->height)
        n += snprintf(line + n, sizeof line - n, " wclip=%u:%08X/%08X", b->state->window_clip_type,
                      b->state->window_clip_h, b->state->window_clip_v);
    if (b->state->poly_offset_fill)
        n += snprintf(line + n, sizeof line - n, " po=%g/%g", b->state->poly_offset_factor,
                      b->state->poly_offset_units);
    if (b->vertices) {
        for (i = 0; i < b->count; i++) {
            const Nv2aVertex *v = &b->vertices[i];
            if (v->x < x0) x0 = v->x;
            if (v->x > x1) x1 = v->x;
            if (v->y < y0) y0 = v->y;
            if (v->y > y1) y1 = v->y;
        }
        n += snprintf(line + n, sizeof line - n, " xy=[%.2f,%.2f]-[%.2f,%.2f]", x0, y0, x1, y1);
        {
            float r0 = 1e30f, r1 = -1e30f;
            for (i = 0; i < b->count; i++) {
                if (b->vertices[i].rhw < r0) r0 = b->vertices[i].rhw;
                if (b->vertices[i].rhw > r1) r1 = b->vertices[i].rhw;
            }
            float z0 = 1e30f, z1 = -1e30f;
            for (i = 0; i < b->count; i++) {
                if (b->vertices[i].z < z0) z0 = b->vertices[i].z;
                if (b->vertices[i].z > z1) z1 = b->vertices[i].z;
            }
            n += snprintf(line + n, sizeof line - n, " rhw=%g..%g z=%g..%g zclip=%g..%g",
                          r0, r1, z0, z1, b->state->depth_min, b->state->depth_max);
        }
    }
    for (st = 0; st < 4 && n < (int)sizeof line - 160; st++) {
        const Nv2aTexture *t = mode == 2 ? b->stages[st] : st == 0 ? b->texture : NULL;
        float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
        if (!t)
            continue;
        if (b->vertices)
            for (i = 0; i < b->count; i++) {
                const Nv2aVertex *v = &b->vertices[i];
                float q = mode == 2 && v->tex[st][3] != 0.0f ? v->tex[st][3] : 1.0f;
                float u = mode == 2 ? v->tex[st][0] / q : v->u;
                float w = mode == 2 ? v->tex[st][1] / q : v->v;
                if (mode == 2 && !t->rect) { u *= (float)t->width; w *= (float)t->height; }
                if (u < u0) u0 = u;
                if (u > u1) u1 = u;
                if (w < v0) v0 = w;
                if (w > v1) v1 = w;
            }
        n += snprintf(line + n, sizeof line - n,
                      " | s%d %08X %ux%u c%02X a%u%u f%08X l%u%s%s uv=[%.2f,%.2f]-[%.2f,%.2f]",
                      st, t->offset, t->width, t->height, t->color, t->addr_u, t->addr_v,
                      t->filter, t->levels, t->rect ? " rect" : "", t->cube ? " cube" : "",
                      u0, v0, u1, v1);
    }
    if (b->state->blend_enable && n < (int)sizeof line - 40)
        n += snprintf(line + n, sizeof line - n, " bl=%X/%X/%X c%08X", b->state->blend_src,
                      b->state->blend_dst, b->state->blend_eq, b->state->blend_color);
    if (b->vertices && b->count && n < (int)sizeof line - 80) {
        float lo[4] = {1e30f, 1e30f, 1e30f, 1e30f}, hi[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
        int c;
        for (i = 0; i < b->count; i++)
            for (c = 0; c < 4; c++) {
                float d = mode == 2 ? b->vertices[i].d0[c]
                                    : (float)((b->vertices[i].diffuse >> (c == 3 ? 24 : 16 - 8 * c)) & 0xFF) / 255.0f;
                if (d < lo[c]) lo[c] = d;
                if (d > hi[c]) hi[c] = d;
            }
        n += snprintf(line + n, sizeof line - n, " d0=[%.2f,%.2f,%.2f,%.2f]-[%.2f,%.2f,%.2f,%.2f]",
                      lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3]);
    }
    if (s_shot_armed && s_shot_log)
        fprintf(stderr, "%s\n", line);
    if (s_replay_log)
        rlog_append(line);
    /* Screen-space passes (a few vertices, register combiners): the whole
     * combiner setup, which decides how a post effect mixes its layers. */
    if (mode == 2 && b->combiner && b->count <= 8 && ((s_shot_armed && s_shot_log) || s_replay_log)) {
        const Nv2aCombiner *rc = b->combiner;
        char rl[2048];
        int k = 0;
        uint32_t ns = rc->control & 0xF;
        k += snprintf(rl + k, sizeof rl - k, "    [RC] ctl=%08X prog=%08X fin=%08X/%08X fc=%08X/%08X",
                      rc->control, rc->stage_program, rc->final0, rc->final1, rc->final_c0, rc->final_c1);
        for (i = 0; i < ns && i < 8 && k < (int)sizeof rl - 120; i++)
            k += snprintf(rl + k, sizeof rl - k, " | %u ci%08X ai%08X co%08X ao%08X k%08X/%08X", i,
                          rc->color_icw[i], rc->alpha_icw[i], rc->color_ocw[i], rc->alpha_ocw[i],
                          rc->factor0[i], rc->factor1[i]);
        for (i = 1; i < 4 && k < (int)sizeof rl - 120; i++) {
            uint32_t m = (rc->stage_program >> (i * 5)) & 0x1F;
            const Nv2aTexture *t = b->stages[i];
            if ((m == 6 || m == 7) && t)
                k += snprintf(rl + k, sizeof rl - k, " | bump%u m=%g,%g,%g,%g l=%g/%g", i,
                              t->bump_mat[0], t->bump_mat[1], t->bump_mat[2], t->bump_mat[3],
                              t->bump_scale, t->bump_offset);
        }
        if (s_shot_armed && s_shot_log)
            fprintf(stderr, "%s\n", rl);
        if (s_replay_log)
            rlog_append(rl);
    }
    if (s_replay_log > 1)
        rbin_draw(b, mode);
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
    ID3D11PixelShader *ps;
    PsVariant *psv;
    float bf[4];
    int st, mode, cull = 0, squeezed, frame;
    uint32_t edge = 0;

    if (!b->count || !ensure_device() || (b->program && !s_vs_cur))
        return;
    if (!(rt = rt_get(s)))
        return;
    s_draw_seq++;
    if (rs->zeta_va)
        zb = zb_get(rs->zeta_va, rt->w * s_sx, rt->h * s_sy);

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
        for (st = 0; st < 4; st++) {
            if (bind_stage(st, b->stages[st], rt, 0, srv, srv + 4, &smp[st], cb.st[st], cb.tsz[st]))
                edge |= 1u << st;
            if (b->stages[st]) {
                memcpy(cb.bm[st], b->stages[st]->bump_mat, sizeof cb.bm[st]);
                cb.bl[st][0] = b->stages[st]->bump_scale;
                cb.bl[st][1] = b->stages[st]->bump_offset;
            }
        }
    } else {
        for (st = 0; st < 4; st++)
            smp[st] = s_samp_linear;
        cb.st[0][0] = cb.st[0][1] = 1.0f;
        if (mode == 1) {
            edge = bind_stage(0, b->texture, rt, 1, srv, srv + 4, &smp[0], cb.st[0], cb.tsz[0]) ? 1u : 0u;
            if (!srv[0])
                mode = 0;          /* undecodable: diffuse, as the CPU path */
        }
    }
    cb.flags[3] = (uint32_t)mode;
    cb.ext[1] = s_edge_clamp && mode ? edge : 0u;
    squeezed = hor_plus_squeeze(rt, b);
    frame = hor_plus_frame_only(rt, b, squeezed);
    hp_mark_sources(rt, b, squeezed);
    if ((s_shot_armed && s_shot_log) || s_replay_log)
        draw_log(s, b, mode, squeezed);
    cb.ext[0] = rs->w_buffer && zb && (rs->depth_test_enable || rs->depth_write) ? 1u : 0u;
    cb.vp[0] = 2.0f / (float)rt->w;
    cb.vp[1] = -2.0f / (float)rt->h;
    cb.ws[0] = 1.0f;
    /* The title's screen-space offset (RECOMP_GPU_SCREEN_OFFSET; the Xbox
     * D3D runtime adds 0.53125 to D3D-style coordinates, so that pixel i
     * samples at D3D x = i) leaves 2D quad edges exactly on sample points:
     * a full-screen cover drawn from 0.53125 misses D3D11's first row and
     * column (centres at +0.5), and at scale N half of each edge pixel.
     * Without MSAA, moving positions back by offset - 0.5/N keeps the
     * NV2A's sample point for the first of each pixel's N x N, and an edge
     * on it is a tie the top-left rule settles as the console does: at
     * scale 1 the sampling is the console's. MSAA samples spread over the
     * pixel, so an edge through its centre covers half of them: there the
     * whole offset comes off, and the edges sit on pixel boundaries (the
     * samples half a guest pixel past the console's). */
    if (s_screen_offset != 0.0f) {
        float k = s_msaa > 1 ? 0.0f : 0.5f;
        cb.ws[2] = -(s_screen_offset - k / (float)s_sx) * cb.vp[0];
        cb.ws[3] = -(s_screen_offset - k / (float)s_sy) * cb.vp[1];
    }
    if (squeezed) {
        cb.ws[0] = 0.75f;
        cb.ws[1] = (float)rt->region_w / (float)rt->w - 1.0f;
    }
    cb.vp[2] = s->zeta_format == 1 ? 1.0f / 65536.0f : 1.0f / 16777216.0f;
    cb.vp[3] = s->zeta_format == 1 ? 65535.0f : 16777215.0f;
    /* Stored depth is zmax - z (zb_get), so z + units is zmax - units. */
    if (s_poly_offset && rs->poly_offset_fill && zb)
        cb.vp[3] -= rs->poly_offset_units;
    if (stencil_volume(rs) && zb) {
        /* Toward passing its depth test: farther for GEQUAL/GREATER. */
        int away = rs->depth_func == 0x204 || rs->depth_func == 0x206;
        int toward = rs->depth_func == 0x201 || rs->depth_func == 0x203;
        cb.vp[3] += away ? -s_volume_zbias : toward ? s_volume_zbias : 0.0f;
    } else if (s_blend_zbias != 0.0f && rs->blend_enable && rs->depth_test_enable && zb)
        cb.vp[3] += s_blend_zbias;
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
        dd.DepthFunc = rs->depth_test_enable ? map_depth_cmp(rs->depth_func)
                                             : D3D11_COMPARISON_ALWAYS;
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

    ps = ps_for(&cb, &psv);
    if (psv && s_psv_check && psv->checks < 40 && psv->checked_px < 50000
        && !b->program) {
        psv->checks++;
        set_target(rt, zb, s->clip_x, s->clip_y, s->width, s->height);
        ID3D11DeviceContext_RSSetState(s_ctx, s_rs[cull]);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, smp);
        ps_check(psv, rt, b);
    }
    set_target(rt, zb, s->clip_x, s->clip_y, s->width, s->height);
    window_clip(rs, s, rt, cb.ws[0] != 1.0f, frame);
    /* The slope term: factor * the polygon's depth slope per guest pixel. The
     * rasteriser's slope is per drawn pixel, in stored (reversed) units. */
    ID3D11DeviceContext_RSSetState(s_ctx,
        s_poly_offset && rs->poly_offset_fill && zb && rs->poly_offset_factor != 0.0f
            ? rs_with_slope(cull, -rs->poly_offset_factor * (float)(s_sx > s_sy ? s_sx : s_sy))
            : s_rs[cull]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(&bd), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, depth_state(&dd),
                                               rs->stencil_ref & 0xFF);
    ID3D11DeviceContext_VSSetShader(s_ctx, b->program ? s_vs_cur->vs : s_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, smp);
    if (cb.ext[1])
        ID3D11DeviceContext_GSSetShader(s_ctx, b->program ? s_gs_cd : s_gs, NULL, 0);
    ID3D11DeviceContext_GSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    if (s_shot_armed && s_shot_log && s_pick[0] >= 0)
    {
        pick_probe(b, &bd, &dd, rs->stencil_ref & 0xFF, bf, rt, zb, s);
        window_clip(rs, s, rt, cb.ws[0] != 1.0f, frame);
    }
    if (b->program)
        vsh_draw(b->program);
    else
        upload_and_draw(b->vertices, b->count);
    if (cb.ext[1])
        ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
    rt->last_frame = s_frame;
    rt->dirty = 1;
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

static void misc_cb2(const float a[4], const float b[4])
{
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_misc, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, a, 16);
        memcpy((uint8_t *)ms.pData + 16, b, 16);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_misc, 0);
    }
}

/* A full-target pass, `vs` and `ps` reading `src[0..nsrc)`, into `rtv`
 * (w x h), within the scissor box (0,0)-(sw,sh). */
static ID3D11SamplerState *s_samp_point;
static void full_pass_n(ID3D11RenderTargetView *rtv, float w, float h, LONG sw, LONG sh,
                        ID3D11VertexShader *vs, ID3D11PixelShader *ps,
                        UINT nsrc, ID3D11ShaderResourceView *const *src)
{
    ID3D11ShaderResourceView *none[8] = {0};
    ID3D11SamplerState *smp[2];
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = w; vp.Height = h;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    sc.left = 0; sc.top = 0; sc.right = sw; sc.bottom = sh;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_opaque, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 1, 1, &s_cb_misc);
    ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_cb_misc);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, nsrc, src);
    smp[0] = s_samp_linear;
    smp[1] = s_samp_point ? s_samp_point : s_samp_linear;
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 2, smp);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, none);
}

static void full_pass(ID3D11RenderTargetView *rtv, float w, float h, LONG sw, LONG sh,
                      ID3D11PixelShader *ps, ID3D11ShaderResourceView *src)
{
    full_pass_n(rtv, w, h, sw, sh, s_vs_full, ps, 1, &src);
}

/* ── SMAA 1x (smaa/, MIT) ──────────────────────────────────────────────────
 *
 * Its three passes on the presented image, at the internal resolution:
 * luma edges -> s_smaa_edges, blend weights (from the area and search
 * lookup textures) -> s_smaa_blend, neighbourhood blending -> s_post_tex.
 * SMAA.hlsl is used as released; the header below is its porting layer
 * (SMAA_CUSTOM_SL, our samplers at fixed registers) and the tail our entry
 * points. Compiled once, when the device is made with RECOMP_GPU_AA=smaa. */
static const char s_smaa_head[] =
"#define SMAA_CUSTOM_SL 1\n"
"#define SMAA_PRESET_HIGH 1\n"
"#define SMAA_RT_METRICS g_metrics\n"
"cbuffer Misc : register(b1) { float4 g_metrics; float4 g_unused; };\n"
"SamplerState LinearSampler : register(s0);\n"
"SamplerState PointSampler : register(s1);\n"
"#define SMAATexture2D(tex) Texture2D tex\n"
"#define SMAATexturePass2D(tex) tex\n"
"#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)\n"
"#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)\n"
"#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)\n"
"#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)\n"
"#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)\n"
"#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)\n"
"#define SMAA_FLATTEN [flatten]\n"
"#define SMAA_BRANCH [branch]\n"
"#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex\n"
"#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)\n"
"#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)\n"
"#line 1 \"SMAA.hlsl\"\n";
static const char s_smaa_tail[] =
"\n#line 1 \"nv2a_d3d11 smaa\"\n"
"Texture2D colorTex : register(t0);\n"
"Texture2D edgesTex : register(t1);\n"
"Texture2D blendTex : register(t2);\n"
"Texture2D areaTex : register(t3);\n"
"Texture2D searchTex : register(t4);\n"
"float2 fs_uv(uint id) { return float2((id << 1) & 2, id & 2); }\n"
"float4 fs_pos(float2 q) { return float4(q * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
"struct VE { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o[3] : TEXCOORD1; };\n"
"VE vs_smaa_edge(uint id : SV_VertexID) {\n"
"  VE v; v.uv = fs_uv(id); v.p = fs_pos(v.uv); SMAAEdgeDetectionVS(v.uv, v.o); return v;\n"
"}\n"
"float2 ps_smaa_edge(VE v) : SV_Target { return SMAALumaEdgeDetectionPS(v.uv, v.o, colorTex); }\n"
"struct VW { float4 p : SV_Position; float2 uv : TEXCOORD0; float2 pix : TEXCOORD1;\n"
"            float4 o[3] : TEXCOORD2; };\n"
"VW vs_smaa_weight(uint id : SV_VertexID) {\n"
"  VW v; v.uv = fs_uv(id); v.p = fs_pos(v.uv);\n"
"  SMAABlendingWeightCalculationVS(v.uv, v.pix, v.o); return v;\n"
"}\n"
"float4 ps_smaa_weight(VW v) : SV_Target {\n"
"  return SMAABlendingWeightCalculationPS(v.uv, v.pix, v.o, edgesTex, areaTex, searchTex, 0);\n"
"}\n"
"struct VN { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o : TEXCOORD1; };\n"
"VN vs_smaa_blend(uint id : SV_VertexID) {\n"
"  VN v; v.uv = fs_uv(id); v.p = fs_pos(v.uv); SMAANeighborhoodBlendingVS(v.uv, v.o); return v;\n"
"}\n"
"float4 ps_smaa_blend(VN v) : SV_Target {\n"
"  return float4(SMAANeighborhoodBlendingPS(v.uv, v.o, colorTex, blendTex).rgb, 1);\n"
"}\n";

static ID3D11VertexShader       *s_smaa_vs[3];
static ID3D11PixelShader        *s_smaa_ps[3];
static ID3D11ShaderResourceView *s_smaa_area, *s_smaa_search;
static ID3D11Texture2D          *s_smaa_tex[2];      /* edges (RG8), weights (RGBA8) */
static ID3D11RenderTargetView   *s_smaa_rtv[2];
static ID3D11ShaderResourceView *s_smaa_srv[2];
static uint32_t                  s_smaa_w, s_smaa_h;

static int smaa_lut(const void *bytes, UINT w, UINT h, UINT pitch, DXGI_FORMAT fmt,
                    ID3D11ShaderResourceView **srv)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *t = NULL;
    HRESULT hr;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = bytes; sd.SysMemPitch = pitch; sd.SysMemSlicePitch = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &t)))
        return 0;
    hr = ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL, srv);
    ID3D11Texture2D_Release(t);
    return SUCCEEDED(hr);
}

/* The shaders and lookup textures; 0 if anything failed. */
static int smaa_init(void)
{
    static const char *const entry[3][2] = {
        { "vs_smaa_edge", "ps_smaa_edge" }, { "vs_smaa_weight", "ps_smaa_weight" },
        { "vs_smaa_blend", "ps_smaa_blend" } };
    size_t nh = sizeof s_smaa_head - 1, nb = sizeof s_smaa_hlsl - 1, nt = sizeof s_smaa_tail - 1;
    char *src = (char *)malloc(nh + nb + nt);
    D3D11_SAMPLER_DESC sd;
    int i, ok = 1;

    if (!src)
        return 0;
    memcpy(src, s_smaa_head, nh);
    memcpy(src + nh, s_smaa_hlsl, nb);
    memcpy(src + nh + nb, s_smaa_tail, nt);
    for (i = 0; i < 3 && ok; i++) {
        ID3DBlob *v = compile_src(src, nh + nb + nt, entry[i][0], "vs_5_0");
        ID3DBlob *p = v ? compile_src(src, nh + nb + nt, entry[i][1], "ps_5_0") : NULL;
        ok = v && p
          && SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(v),
                                                       ID3D10Blob_GetBufferSize(v), NULL,
                                                       &s_smaa_vs[i]))
          && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(p),
                                                      ID3D10Blob_GetBufferSize(p), NULL,
                                                      &s_smaa_ps[i]));
        if (v) ID3D10Blob_Release(v);
        if (p) ID3D10Blob_Release(p);
    }
    free(src);
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return ok
        && smaa_lut(areaTexBytes, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH,
                    DXGI_FORMAT_R8G8_UNORM, &s_smaa_area)
        && smaa_lut(searchTexBytes, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH,
                    DXGI_FORMAT_R8_UNORM, &s_smaa_search)
        && SUCCEEDED(ID3D11Device_CreateSamplerState(s_dev, &sd, &s_samp_point));
}

/* Its two intermediate targets, at the image's size. */
static int smaa_targets(uint32_t w, uint32_t h)
{
    static const DXGI_FORMAT fmt[2] = { DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM };
    D3D11_TEXTURE2D_DESC td;
    int i;
    if (s_smaa_tex[0] && s_smaa_w == w && s_smaa_h == h)
        return 1;
    for (i = 0; i < 2; i++) {
        if (s_smaa_srv[i]) ID3D11ShaderResourceView_Release(s_smaa_srv[i]);
        if (s_smaa_rtv[i]) ID3D11RenderTargetView_Release(s_smaa_rtv[i]);
        if (s_smaa_tex[i]) ID3D11Texture2D_Release(s_smaa_tex[i]);
        s_smaa_srv[i] = NULL; s_smaa_rtv[i] = NULL; s_smaa_tex[i] = NULL;
    }
    s_smaa_w = s_smaa_h = 0;
    for (i = 0; i < 2; i++) {
        memset(&td, 0, sizeof td);
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt[i];
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_smaa_tex[i]))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_smaa_tex[i],
                                                          NULL, &s_smaa_rtv[i]))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_smaa_tex[i],
                                                            NULL, &s_smaa_srv[i])))
            return 0;
    }
    s_smaa_w = w; s_smaa_h = h;
    return 1;
}

/* SMAA from `src` (w x h, the region sw x sh) into s_post_tex. */
static int smaa_run(ID3D11ShaderResourceView *src, uint32_t w, uint32_t h, LONG sw, LONG sh)
{
    static const float zero[4] = {0, 0, 0, 0};
    ID3D11ShaderResourceView *in[5];
    float m[4], u[4] = {0, 0, 0, 0};

    if (!smaa_targets(w, h))
        return 0;
    m[0] = 1.0f / (float)w; m[1] = 1.0f / (float)h; m[2] = (float)w; m[3] = (float)h;
    misc_cb2(m, u);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_smaa_rtv[0], zero);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_smaa_rtv[1], zero);
    in[0] = src; in[1] = s_smaa_srv[0]; in[2] = s_smaa_srv[1];
    in[3] = s_smaa_area; in[4] = s_smaa_search;
    full_pass_n(s_smaa_rtv[0], (float)w, (float)h, sw, sh, s_smaa_vs[0], s_smaa_ps[0], 1, in);
    in[1] = s_smaa_srv[0]; in[2] = NULL;
    full_pass_n(s_smaa_rtv[1], (float)w, (float)h, sw, sh, s_smaa_vs[1], s_smaa_ps[1], 5, in);
    in[2] = s_smaa_srv[1];
    full_pass_n(s_post_rtv, (float)w, (float)h, sw, sh, s_smaa_vs[2], s_smaa_ps[2], 3, in);
    return 1;
}

/* A grown multisampled target: its single-sampled copy already holds the
 * old pixels (w x h, scaled); draw them into the samples. */
static void blit_into(Rt *rt, uint32_t w, uint32_t h)
{
    static const float zero[4] = {0, 0, 0, 0};
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, zero);
    full_pass(rt->rtv, (float)(rt->w * s_sx), (float)(rt->h * s_sy),
              (LONG)w, (LONG)h, s_ps_blit, rt->srv);
    rt->dirty = 1;
}

/* The output pass's shader and constant buffer, made the first time it
 * runs; 0 (and the pass stays off) if that fails. */
static int final_init(void)
{
    static int state;           /* 0 not tried, 1 ready, -1 failed */
    if (!state) {
        ID3DBlob *b = compile_src(s_hlsl_final, sizeof s_hlsl_final - 1, "ps_final", "ps_5_0");
        state = b && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev,
                                   ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b),
                                   NULL, &s_ps_final))
             && make_buffer(64, D3D11_BIND_CONSTANT_BUFFER, &s_cb_final) ? 1 : -1;
        if (b)
            ID3D10Blob_Release(b);
        if (state < 0)
            d3d_log("output pass", E_FAIL);
    }
    return state > 0;
}

/* The scaled image the output pass reads: the picture's size on the window. */
static int out_target(uint32_t w, uint32_t h)
{
    if (s_out_tex && s_out_w == w && s_out_h == h)
        return 1;
    if (s_out_srv) ID3D11ShaderResourceView_Release(s_out_srv);
    if (s_out_rtv) ID3D11RenderTargetView_Release(s_out_rtv);
    if (s_out_tex) ID3D11Texture2D_Release(s_out_tex);
    s_out_srv = NULL; s_out_rtv = NULL; s_out_tex = NULL; s_out_w = s_out_h = 0;
    if (!make_color_tex(w, h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                        &s_out_tex)
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_out_tex,
                                                      NULL, &s_out_rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_out_tex,
                                                        NULL, &s_out_srv)))
        return 0;
    s_out_w = w; s_out_h = h;
    return 1;
}

/* The output pass's constants for a picture of the title's `lines` x
 * `cols`, shown `w` x `h` on the window. */
static void final_cb(uint32_t w, uint32_t h, float lines, float cols)
{
    D3D11_MAPPED_SUBRESOURCE ms;
    float c[16], mask = 0.35f, d = 1.0f - mask, full = 3.0f / (1.0f + 2.0f * d);
    memset(c, 0, sizeof c);
    c[0] = 1.0f / (float)w; c[1] = 1.0f / (float)h; c[2] = (float)w; c[3] = (float)h;
    c[4] = s_sharpen; c[5] = (float)s_crt; c[6] = lines; c[7] = cols;
    c[8] = mask;                /* aperture grille */
    c[9] = 0.85f;               /* scanlines: 0 none, 1 full beam shape */
    c[10] = 0.06f;              /* glow */
    c[11] = 0.06f;              /* curvature (curved only) */
    c[12] = s_hdr ? 1.0f : 0.0f;
    c[13] = s_hdr_white / 80.0f;
    c[14] = s_hdr_peak / 80.0f;
    /* The grille darkens by (1 + 2d) / 3. HDR has the headroom to give it
     * back; SDR gets back part, as more only clips the bright colours. */
    c[15] = s_hdr ? full : 1.0f + (full - 1.0f) * 0.6f;
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_final, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, c, sizeof c);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_final, 0);
    }
}

/* The edge pass's target: the size of the presented texture. */
static int post_target(uint32_t w, uint32_t h)
{
    if (s_post_tex && s_post_w == w && s_post_h == h)
        return 1;
    if (s_post_srv) ID3D11ShaderResourceView_Release(s_post_srv);
    if (s_post_rtv) ID3D11RenderTargetView_Release(s_post_rtv);
    if (s_post_tex) ID3D11Texture2D_Release(s_post_tex);
    s_post_srv = NULL; s_post_rtv = NULL; s_post_tex = NULL; s_post_w = s_post_h = 0;
    if (!make_color_tex(w, h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                        &s_post_tex)
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_post_tex,
                                                      NULL, &s_post_rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_post_tex,
                                                        NULL, &s_post_srv))) {
        d3d_log("edge pass target", E_FAIL);
        s_post_aa = 0;
        return 0;
    }
    s_post_w = w; s_post_h = h;
    return 1;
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
        /* The colour clear covers SET_CLEAR_RECT when the title sent one, not
         * the surface clip: JSRF's graffiti picker clears each cell of its
         * work image with the clip on the whole image, and clearing all of it
         * erased the cells drawn before. Kept inside the target. */
        uint32_t x0 = s->clip_x, y0 = s->clip_y;
        uint32_t x1 = s->clip_x + s->width, y1 = s->clip_y + s->height;
        if ((rs->clear_rect_set & 3) == 3) {
            x0 = rs->clear_rect_h & 0xFFFFu; x1 = (rs->clear_rect_h >> 16) + 1;
            y0 = rs->clear_rect_v & 0xFFFFu; y1 = (rs->clear_rect_v >> 16) + 1;
        }
        if (x1 > rt->w) x1 = rt->w;
        if (y1 > rt->h) y1 = rt->h;
        if (x0 >= x1 || y0 >= y1) {
            /* Nothing of the target inside the rectangle. */
        } else if (mask == 0xF && x0 == 0 && y0 == 0 && x1 >= rt->w && y1 >= rt->h) {
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, c);
        } else {
            /* Part of the target, or some channels: a quad. */
            D3D11_BLEND_DESC bd;
            ID3D11ShaderResourceView *none[8] = {0};
            memset(&bd, 0, sizeof bd);
            bd.RenderTarget[0].RenderTargetWriteMask = (UINT8)mask;
            misc_cb(c, 0.0f, 0.0f);
            set_target(rt, NULL, x0, y0, x1 - x0, y1 - y0);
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
        Zb *zb = zb_get(rs->zeta_va, rt->w * s_sx, rt->h * s_sy);
        if (zb) {
            UINT cf = ((flags & 1) ? D3D11_CLEAR_DEPTH : 0)
                    | ((flags & 2) ? D3D11_CLEAR_STENCIL : 0);
            float depth = s->zeta_format == 1
                ? (float)(0xFFFFu - (zstencil & 0xFFFF)) * (1.0f / 65536.0f)
                : (float)(0xFFFFFFu - (zstencil >> 8)) * (1.0f / 16777216.0f);
            ID3D11DeviceContext_ClearDepthStencilView(s_ctx, zb->dsv, cf, depth,
                                                      (UINT8)(zstencil & 0xFF));
        }
    }
    rt->last_frame = s_frame;
    rt->dirty = 1;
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

/* The peak brightness (nits) of the display showing the window, if Windows
 * has it in HDR mode; 0 if not, or if that can't be told. Every adapter's
 * outputs are searched: on a hybrid laptop the built-in display hangs off
 * the integrated GPU while the game draws on the other. */
static float hdr_display_peak(void)
{
    HMONITOR mon = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST);
    IDXGIFactory1 *f = NULL;
    IDXGIAdapter1 *ad = NULL;
    float peak = 0.0f;
    UINT a, i;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f)))
        return 0.0f;
    for (a = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, a, &ad)); a++) {
        IDXGIOutput *o = NULL;
        for (i = 0; SUCCEEDED(IDXGIAdapter1_EnumOutputs(ad, i, &o)); i++) {
            DXGI_OUTPUT_DESC od;
            IDXGIOutput6 *o6 = NULL;
            DXGI_OUTPUT_DESC1 d1;
            if (SUCCEEDED(IDXGIOutput_GetDesc(o, &od)) && od.Monitor == mon
                && SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput6, (void **)&o6))) {
                if (SUCCEEDED(IDXGIOutput6_GetDesc1(o6, &d1))
                    && d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                    peak = d1.MaxLuminance > 80.0f ? d1.MaxLuminance : 1000.0f;
                IDXGIOutput6_Release(o6);
            }
            IDXGIOutput_Release(o);
        }
        IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(f);
    return peak;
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
    /* HDR (RECOMP_GPU_HDR): a half-float chain in scRGB, only when the
     * window's display is in HDR mode -- otherwise Windows would map it back
     * to SDR, clipping what the output pass brightened. The peak is the
     * display's unless RECOMP_GPU_HDR_PEAK says; left to the display, it
     * stops at three times paper white, so white text doesn't glare. */
    if (s_hdr_want) {
        float peak = hdr_display_peak();
        if (peak > 0.0f && final_init()) {
            if (s_hdr_peak <= 0.0f) {
                /* Left to the display: never ask more than it says it
                 * can show (an uncalibrated panel can say very little;
                 * Windows' HDR Calibration app fixes that). */
                if (peak < s_hdr_white) {
                    fprintf(stderr, "  [GPU-D3D11] HDR: paper white %.0f is above the display's "
                            "peak; lowered to %.0f\n", s_hdr_white, peak);
                    s_hdr_white = peak;
                }
                s_hdr_peak = peak < 3.0f * s_hdr_white ? peak : 3.0f * s_hdr_white;
            }
            if (s_hdr_peak < s_hdr_white)
                s_hdr_peak = s_hdr_white;
            s_hdr = 1;
            fprintf(stderr, "  [GPU-D3D11] HDR: display peak %.0f nits; paper white %.0f, "
                    "highlights to %.0f\n", peak, s_hdr_white, s_hdr_peak);
        } else {
            fprintf(stderr, "  [GPU-D3D11] HDR: the display is not in HDR mode "
                    "(Windows display settings); presenting SDR\n");
        }
    }
    client_size(&s_bw, &s_bh);
    memset(&d, 0, sizeof d);
    d.Width = s_bw;
    d.Height = s_bh;
    d.Format = s_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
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
    if (SUCCEEDED(hr) && s_hdr) {
        IDXGISwapChain3 *c3 = NULL;
        UINT sup = 0;
        if (FAILED(IDXGISwapChain1_QueryInterface(s_chain, &IID_IDXGISwapChain3, (void **)&c3))
            || FAILED(IDXGISwapChain3_CheckColorSpaceSupport(c3,
                          DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &sup))
            || !(sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
            || FAILED(IDXGISwapChain3_SetColorSpace1(c3, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) {
            /* Keep the chain; the output pass then writes SDR values,
             * which scRGB shows as they are. */
            fprintf(stderr, "  [GPU-D3D11] HDR: scRGB not accepted; presenting SDR\n");
            s_hdr = 0;
        }
        if (c3)
            IDXGISwapChain3_Release(c3);
    }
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

/* RECOMP_GPU_REPLAY=<dir>: the last RECOMP_GPU_REPLAY_FRAMES (default 30)
 * presented frames are kept on the GPU, exactly as shown, and F9 in the
 * window writes them to <dir>/<set>_<n>_f<frame>.png, oldest first. For glitches
 * that last a frame or two and come and go: press F9 after seeing one.
 * Writing them pauses the game for a second or two. */
static ID3D11Texture2D *s_replay[120];
static uint32_t         s_replay_frame[120];
static int              s_replay_n = -1, s_replay_next, s_replay_count;
static uint32_t         s_replay_w, s_replay_h;
static const char      *s_replay_dir;

/* RECOMP_GPU_REPLAY_LOG=2: every texture drawn in the replay frames, level
 * 0 as the GPU has it (a texture pack's image when one is showing). */
static void replay_save_textures(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_TEX; i++) {
        Tex *e = &s_tex[i];
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D *stg = NULL;
        D3D11_MAPPED_SUBRESOURCE ms;
        uint32_t *pix, y;
        char path[MAX_PATH];
        if (!e->tex || e->key.cube || s_frame - e->used_frame > (uint32_t)s_replay_n + 2)
            continue;
        ID3D11Texture2D_GetDesc(e->tex, &td);
        td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stg)))
            continue;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)stg, 0, 0, 0, 0,
                                                  (ID3D11Resource *)e->tex, 0, NULL);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stg, 0,
                                              D3D11_MAP_READ, 0, &ms))) {
            if ((pix = (uint32_t *)malloc((size_t)td.Width * td.Height * 4)) != NULL) {
                for (y = 0; y < td.Height; y++)
                    memcpy(pix + (size_t)y * td.Width,
                           (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, td.Width * 4);
                snprintf(path, sizeof path, "%s\\tex_%08X_%ux%u%s.png", s_replay_dir,
                         (unsigned)e->key.offset, e->key.width, e->key.height,
                         e->hd ? "_hd" : "");
                n += tex_pack_save_png(path, pix, td.Width, td.Height);
                free(pix);
            }
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stg, 0);
        }
        ID3D11Texture2D_Release(stg);
    }
    fprintf(stderr, "  [REPLAY] F9: saved %d textures\n", n);
}

static void replay_save(void)
{
    static int set;
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *st = NULL;
    uint32_t *row = NULL;
    int i, saved = 0;

    memset(&td, 0, sizeof td);
    td.Width = s_replay_w;
    td.Height = s_replay_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CreateDirectoryA(s_replay_dir, NULL);
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st))
        || (row = (uint32_t *)malloc((size_t)s_replay_w * s_replay_h * 4)) == NULL) {
        if (st) ID3D11Texture2D_Release(st);
        return;
    }
    set++;
    for (i = 0; i < s_replay_count; i++) {
        int k = (s_replay_next - s_replay_count + i + s_replay_n) % s_replay_n;
        D3D11_MAPPED_SUBRESOURCE ms;
        char path[MAX_PATH];
        uint32_t y, x;
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st,
                                         (ID3D11Resource *)s_replay[k]);
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms)))
            continue;
        for (y = 0; y < s_replay_h; y++) {
            const uint32_t *src = (const uint32_t *)((const uint8_t *)ms.pData + (size_t)y * ms.RowPitch);
            uint32_t *dst = row + (size_t)y * s_replay_w;
            for (x = 0; x < s_replay_w; x++)
                dst[x] = src[x] | 0xFF000000u;
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        snprintf(path, sizeof path, "%s\\%02d_%02d_f%06u.png", s_replay_dir, set, i,
                 s_replay_frame[k]);
        saved += tex_pack_save_png(path, row, s_replay_w, s_replay_h);
        if (s_replay_log && s_rlog[k]) {
            FILE *lf;
            snprintf(path, sizeof path, "%s\\%02d_%02d_f%06u.txt", s_replay_dir, set, i,
                     s_replay_frame[k]);
            if ((lf = fopen(path, "w")) != NULL) {
                fputs(s_rlog[k], lf);
                fclose(lf);
            }
        }
        if (s_replay_log > 1 && s_rbin[k] && s_rbin_len[k]) {
            FILE *bf;
            snprintf(path, sizeof path, "%s\\%02d_%02d_f%06u.bin", s_replay_dir, set, i,
                     s_replay_frame[k]);
            if ((bf = fopen(path, "wb")) != NULL) {
                fwrite(s_rbin[k], 1, s_rbin_len[k], bf);
                fclose(bf);
            }
        }
    }
    free(row);
    ID3D11Texture2D_Release(st);
    if (s_replay_log > 1)
        replay_save_textures();
    fprintf(stderr, "  [REPLAY] F9: saved %d frames (set %d, frames %u-%u) to %s\n", saved,
            set, s_replay_frame[(s_replay_next - s_replay_count + s_replay_n) % s_replay_n],
            s_replay_frame[(s_replay_next - 1 + s_replay_n) % s_replay_n], s_replay_dir);
}

/* The back buffer just drawn, into the ring; F9 writes the ring out. */
static void replay_capture(void)
{
    ID3D11Texture2D *back = NULL;
    int i;

    if (s_replay_n < 0) {
        const char *e = getenv("RECOMP_GPU_REPLAY");
        s_replay_dir = e && *e ? e : NULL;
        e = getenv("RECOMP_GPU_REPLAY_FRAMES");
        s_replay_n = s_replay_dir ? (e && atoi(e) > 0 ? atoi(e) : 30) : 0;
        if (s_replay_n > 120)
            s_replay_n = 120;
        e = getenv("RECOMP_GPU_REPLAY_LOG");
        s_replay_log = s_replay_n && e && (e[0] == '1' || e[0] == '2') ? e[0] - '0' : 0;
        if (s_replay_n)
            fprintf(stderr, "  [REPLAY] keeping the last %d frames; F9 saves them to %s\n",
                    s_replay_n, s_replay_dir);
    }
    if (!s_replay_n || s_hdr)   /* its copies and PNGs are 8-bit BGRA */
        return;
    if (s_replay_w != s_bw || s_replay_h != s_bh) {
        for (i = 0; i < s_replay_n; i++)
            if (s_replay[i]) {
                ID3D11Texture2D_Release(s_replay[i]);
                s_replay[i] = NULL;
            }
        s_replay_w = s_bw;
        s_replay_h = s_bh;
        s_replay_next = s_replay_count = 0;
    }
    if (!s_replay[s_replay_next]) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = s_bw;
        td.Height = s_bh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_replay[s_replay_next])))
            return;
    }
    if (FAILED(IDXGISwapChain1_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&back)))
        return;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_replay[s_replay_next],
                                     (ID3D11Resource *)back);
    ID3D11Texture2D_Release(back);
    s_replay_frame[s_replay_next] = s_frame;
    s_replay_next = (s_replay_next + 1) % s_replay_n;
    /* The next frame's draws go in the slot its image will. */
    s_rlog_cur = s_replay_next;
    s_rlog_len[s_rlog_cur] = 0;
    if (s_rlog[s_rlog_cur])
        s_rlog[s_rlog_cur][0] = 0;
    s_rbin_len[s_rlog_cur] = 0;
    s_rbin_draw = 0;
    if (s_replay_count < s_replay_n)
        s_replay_count++;
    if (xbox_FramebufferWindowTakeReplayRequest() && s_replay_count)
        replay_save();
}

static void present(void)
{
    static const float black[4] = {0, 0, 0, 1};
    ID3D11ShaderResourceView *none[8] = {0};
    ID3D11ShaderResourceView *src;
    uint32_t va, pitch, cw, ch, tw, th;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    float lw, lh, k, a[4], b[4];
    int fx = 0;
    Rt *rt;

    if (!ensure_chain())
        return;
    if (IsIconic(s_hwnd))
        return;                 /* minimised: no client area to fit */
    client_size(&cw, &ch);
    if (cw != s_bw || ch != s_bh || !s_back_rtv) {
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        if (s_back_rtv)
            ID3D11RenderTargetView_Release(s_back_rtv);
        s_back_rtv = NULL;
        if (FAILED(IDXGISwapChain1_ResizeBuffers(s_chain, 0, cw, ch, DXGI_FORMAT_UNKNOWN,
                                                 s_tear_flags))
            || !make_back_rtv())
            return;
        s_bw = cw;
        s_bh = ch;
    }
    if (nv2a_backend_presented(&va, &pitch) && (rt = rt_find(va)) && rt->region_w) {
        rt_resolve(rt);
        src = rt->srv;
        tw = rt->w * s_sx;
        th = rt->h * s_sy;
        if (s_post_aa == POST_SMAA && post_target(tw, th)) {
            if (smaa_run(rt->srv, tw, th, (LONG)(rt->region_w * s_sx),
                         (LONG)(rt->region_h * s_sy)))
                src = s_post_srv;
        } else if (s_post_aa == POST_EDGE && post_target(tw, th)) {
            a[0] = 1.0f / (float)tw; a[1] = 1.0f / (float)th;
            a[2] = (float)(tw - 1); a[3] = (float)(th - 1);
            b[0] = 0.05f; b[1] = 0.125f; b[2] = b[3] = 0.0f;
            misc_cb2(a, b);
            full_pass(s_post_rtv, (float)tw, (float)th, (LONG)(rt->region_w * s_sx),
                      (LONG)(rt->region_h * s_sy), s_ps_edge, rt->srv);
            src = s_post_srv;
        }
    } else {
        rt = NULL;
    }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_back_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
    if (rt) {
        /* The frame's logical shape (the anti-aliased surface is 2x in each
         * scaled direction), fitted and centred; 16:9 when the title was
         * told the TV is widescreen (it then draws anamorphic). */
        lh = (float)rt->region_h / (float)rt->aa_sy;
        lw = s_wide ? lh * (16.0f / 9.0f) : (float)rt->region_w / (float)rt->aa_sx;
        k = (float)s_bw / lw < (float)s_bh / lh ? (float)s_bw / lw : (float)s_bh / lh;
        vp.Width = lw * k;
        vp.Height = lh * k;
        vp.TopLeftX = ((float)s_bw - vp.Width) * 0.5f;
        vp.TopLeftY = ((float)s_bh - vp.Height) * 0.5f;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        /* The output pass: whole pixels, so its image maps 1:1. */
        if ((s_sharpen > 0.0f || s_crt || s_hdr) && final_init()) {
            vp.Width = (float)(int)(vp.Width + 0.5f);
            vp.Height = (float)(int)(vp.Height + 0.5f);
            vp.TopLeftX = (float)(int)vp.TopLeftX;
            vp.TopLeftY = (float)(int)vp.TopLeftY;
            if (vp.Width >= 1.0f && vp.Height >= 1.0f
                && out_target((uint32_t)vp.Width, (uint32_t)vp.Height))
                fx = 1;
        }
        sc.left = 0; sc.top = 0; sc.right = (LONG)s_bw; sc.bottom = (LONG)s_bh;
        a[0] = (float)rt->region_w / (float)rt->w;
        a[1] = (float)rt->region_h / (float)rt->h;
        a[2] = a[3] = 0.0f;
        b[0] = (float)(rt->region_w * s_sx) / vp.Width;
        b[1] = (float)(rt->region_h * s_sy) / vp.Height;
        b[2] = 1.0f / (float)tw;
        b[3] = 1.0f / (float)th;
        misc_cb2(a, b);
        if (fx) {
            /* ps_down into the picture-sized image, then the output pass
             * from it onto the window. */
            D3D11_VIEWPORT ov = vp;
            D3D11_RECT os;
            ov.TopLeftX = ov.TopLeftY = 0.0f;
            os.left = 0; os.top = 0; os.right = (LONG)s_out_w; os.bottom = (LONG)s_out_h;
            ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_out_rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &ov);
            ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &os);
        } else {
            ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
            ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
        }
        ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0]);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_opaque, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
        ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_full, NULL, 0);
        ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
        ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_down, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_cb_misc);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &src);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_samp_linear);
        ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, none);
        if (fx) {
            final_cb(s_out_w, s_out_h, lh, lw);
            ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_back_rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
            ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
            ID3D11DeviceContext_PSSetShader(s_ctx, s_ps_final, NULL, 0);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 2, 1, &s_cb_final);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &s_out_srv);
            ID3D11DeviceContext_Draw(s_ctx, 3, 0);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, none);
        }
    }
    replay_capture();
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
    if (!staging || sw != rt->w * s_sx || shh != rt->h * s_sy) {
        D3D11_TEXTURE2D_DESC td;
        if (staging)
            ID3D11Texture2D_Release(staging);
        staging = NULL;
        memset(&td, 0, sizeof td);
        td.Width = rt->w * s_sx; td.Height = rt->h * s_sy;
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
    rt_resolve(rt);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)staging, (ID3D11Resource *)rt->tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &ms)))
        return;
    mem = (uint8_t *)xbox_GetMemoryOffset() + va;
    for (y = 0; y < rt->region_h; y++) {
        const uint32_t *src = (const uint32_t *)((const uint8_t *)ms.pData
                                                 + (size_t)y * s_sy * ms.RowPitch);
        uint8_t *dst = mem + (size_t)y * pitch;
        if (rt->bpp == 4) {
            if (s_sx == 1)
                memcpy(dst, src, (size_t)rt->region_w * 4);
            else
                for (x = 0; x < rt->region_w; x++)
                    ((uint32_t *)dst)[x] = src[x * s_sx];
        } else if (rt->bpp == 2) {
            for (x = 0; x < rt->region_w; x++) {
                uint32_t p = src[x * s_sx];
                ((uint16_t *)dst)[x] = (uint16_t)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0)
                                                | ((p >> 3) & 0x001F));
            }
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)staging, 0);
    rt->mem_hash = rt_mem_hash(rt);
}

/* RECOMP_GPU_SHOT=<file>: while <file> exists, the next presented surface
 * is written whole, at the internal scale, to <file>-<n>.bmp and <file> is
 * deleted. The executor's frame dumps read the guest copy, which holds the
 * native-size image, so they cannot show what scaling did.
 *
 * F12 (fb_present.c) prints "[MARK] n" with the time and frame, for finding
 * a moment in the log after playing, and with RECOMP_SCREENSHOT_DIR=<dir>
 * also saves the frame there as <dir>/mark-<date>-<n>.png. */
extern int xbox_FramebufferWindowTakeMarkRequest(void);
static LARGE_INTEGER s_t0;       /* the first flip: times in the log count from it */
static int s_hitch_skip;         /* a screenshot was saved: the next flip is late by that */

static double run_secs(void)
{
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    return s_t0.QuadPart ? (double)(now.QuadPart - s_t0.QuadPart) / (double)f.QuadPart : 0.0;
}

/* RECOMP_GPU_PICK=black (debug): an F12 mark aims the pick at the frame on
 * screen's pure-black pixels (colour 0, what a clear leaves where nothing
 * drew) in its lower two thirds -- a 64x64 box round their median -- so a
 * passing hole in the scene can be probed without knowing where it will be. */
static int s_pick_black;
static void pick_black(void)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE ms;
    ID3D11Texture2D *st = NULL;
    uint32_t va, pitch, w, h, x, y, n = 0;
    uint32_t *hx, *hy;
    Rt *rt;

    if (!nv2a_backend_presented(&va, &pitch) || !(rt = rt_find(va)) || !rt->region_w)
        return;
    w = rt->region_w * s_sx;
    h = rt->region_h * s_sy;
    memset(&td, 0, sizeof td);
    td.Width = rt->w * s_sx; td.Height = rt->h * s_sy;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hx = (uint32_t *)calloc(w, sizeof *hx);
    hy = (uint32_t *)calloc(h, sizeof *hy);
    if (!hx || !hy || FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st))) {
        free(hx); free(hy);
        return;
    }
    rt_resolve(rt);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt->tex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms))) {
        for (y = h / 3; y < h; y++) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)ms.pData
                                                     + (size_t)y * ms.RowPitch);
            for (x = 0; x < w; x++)
                if (!(row[x] & 0xFFFFFFu)) {
                    hx[x]++;
                    hy[y]++;
                    n++;
                }
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
    if (n >= 64) {
        uint32_t acc = 0, mx = 0, my = 0;
        for (x = 0; x < w && acc < n / 2; x++)
            acc += hx[x];
        mx = x;
        for (acc = 0, y = 0; y < h && acc < n / 2; y++)
            acc += hy[y];
        my = y;
        s_pick[0] = (int)(mx > 32 ? mx - 32 : 0);
        s_pick[1] = (int)(my > 32 ? my - 32 : 0);
        s_pick[2] = s_pick[3] = 64;
        fprintf(stderr, "  [PICK] black pixels: %u, probing %d,%d 64x64\n", n, s_pick[0], s_pick[1]);
    } else {
        s_pick[0] = -1;
        fprintf(stderr, "  [PICK] black pixels: %u, no probe\n", n);
    }
    free(hx);
    free(hy);
}

static void gpu_shot(void)
{
    static const char *trig, *dir;
    static int init, n, marks;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE ms;
    ID3D11Texture2D *st = NULL;
    uint32_t va, pitch, w, h, y;
    char path[MAX_PATH];
    FILE *f;
    Rt *rt;
    int mark = 0, req;
    static int mark_pending;

    if (!init) {
        init = 1;
        trig = getenv("RECOMP_GPU_SHOT");
        if (trig && !*trig)
            trig = NULL;
        dir = getenv("RECOMP_SCREENSHOT_DIR");
        if (dir && !*dir)
            dir = NULL;
        s_shot_log = getenv("RECOMP_GPU_SHOT_LOG") != NULL;
    }
    req = xbox_FramebufferWindowTakeMarkRequest();
    if (req && s_shot_log && !mark_pending) {
        /* With RECOMP_GPU_SHOT_LOG an F12 mark logs the next frame's draws
         * too, and shoots that frame. */
        mark_pending = 1;
        if (s_pick_black)
            pick_black();
        s_shot_armed = 1;
        fprintf(stderr, "  [DRAW] ---- frame start (mark)\n");
        return;
    }
    if (req || mark_pending) {
        SYSTEMTIME lt;
        if (mark_pending) {
            mark_pending = 0;
            s_shot_armed = 0;
        }
        GetLocalTime(&lt);
        marks++;
        fprintf(stderr, "[MARK] %d at %02u:%02u:%02u, %.1f s, frame %u\n", marks,
                lt.wHour, lt.wMinute, lt.wSecond, run_secs(), (unsigned)s_frame);
        if (dir) {
            CreateDirectoryA(dir, NULL);
            snprintf(path, sizeof path, "%s/mark-%04u%02u%02u-%02u%02u%02u-%d.png", dir,
                     lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond, marks);
            mark = 1;
        }
    }
    if (!mark) {
        if (!trig || GetFileAttributesA(trig) == INVALID_FILE_ATTRIBUTES)
            return;
        if (s_shot_log && !s_shot_armed) {
            /* Log the next frame's draws, then shoot it. */
            s_shot_armed = 1;
            fprintf(stderr, "  [DRAW] ---- frame start\n");
            return;
        }
        s_shot_armed = 0;
        DeleteFileA(trig);
        snprintf(path, sizeof path, "%s-%03d.bmp", trig, n++);
    }
    if (!nv2a_backend_presented(&va, &pitch) || !(rt = rt_find(va)) || !rt->region_w)
        return;
    w = rt->region_w * s_sx;
    h = rt->region_h * s_sy;
    memset(&td, 0, sizeof td);
    td.Width = rt->w * s_sx; td.Height = rt->h * s_sy;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return;
    rt_resolve(rt);
    /* With edge smoothing, what present() showed: its pass is the same size. */
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st,
                                     (ID3D11Resource *)(s_post_aa && s_post_tex
                                                        && s_post_w == td.Width
                                                        && s_post_h == td.Height
                                                        ? s_post_tex : rt->tex));
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &ms))) {
        if (mark) {
            /* Opaque: the surface's alpha is whatever the title left there. */
            uint32_t *pix = (uint32_t *)malloc((size_t)w * h * 4), x;
            if (pix) {
                for (y = 0; y < h; y++) {
                    const uint32_t *row = (const uint32_t *)((const uint8_t *)ms.pData
                                                             + (size_t)y * ms.RowPitch);
                    for (x = 0; x < w; x++)
                        pix[(size_t)y * w + x] = row[x] | 0xFF000000u;
                }
                s_hitch_skip = 1;
                if (tex_pack_save_png(path, pix, w, h))
                    fprintf(stderr, "[MARK] screenshot %s\n", path);
                free(pix);
            }
        } else if ((f = fopen(path, "wb")) != NULL) {
            uint8_t hdr[54] = {'B', 'M'};
            uint32_t img = w * h * 4, v;
            v = 54 + img;  memcpy(hdr + 2, &v, 4);
            v = 54;        memcpy(hdr + 10, &v, 4);
            v = 40;        memcpy(hdr + 14, &v, 4);
            memcpy(hdr + 18, &w, 4);
            v = (uint32_t)-(int32_t)h; memcpy(hdr + 22, &v, 4);   /* top-down */
            hdr[26] = 1; hdr[28] = 32;
            memcpy(hdr + 34, &img, 4);
            fwrite(hdr, 1, sizeof hdr, f);
            for (y = 0; y < h; y++)
                fwrite((const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, 4, w, f);
            fclose(f);
            fprintf(stderr, "  [GPU-D3D11] screenshot %s (%ux%u)\n", path, w, h);
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
}

/* RECOMP_HITCH_MS=<ms>: a flip that comes that long or more after the one
 * before prints "[HITCH]" with its length, the time and the frame, so a
 * stutter seen while playing can be found in the log (default 0, off).
 * Paced to 60 Hz a frame is 16.7 ms; loading screens hitch by design.
 * The line splits the gap: "work", from the last Present's return to this
 * flip (the title and the executor), and "present", how long that Present
 * blocked (a GPU behind, or the wait for vsync). */
static LARGE_INTEGER s_present_end;

static void hitch_note(void)
{
    static int init;
    static double limit;
    static LARGE_INTEGER last, freq;
    LARGE_INTEGER now;

    if (!init) {
        const char *e = getenv("RECOMP_HITCH_MS");
        init = 1;
        limit = e ? atof(e) : 0.0;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&s_t0);
    }
    QueryPerformanceCounter(&now);
    if (limit > 0.0 && last.QuadPart && !s_hitch_skip) {
        double ms = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
        if (ms >= limit) {
            double f = 1000.0 / (double)freq.QuadPart;
            if (s_present_end.QuadPart > last.QuadPart)
                fprintf(stderr, "[HITCH] %.0f ms at %.1f s, frame %u, work %.1f ms,"
                        " present %.1f ms, new targets %u, depth %u, snapshots %u\n", ms,
                        run_secs(),
                        (unsigned)s_frame,
                        (double)(now.QuadPart - s_present_end.QuadPart) * f,
                        (double)(s_present_end.QuadPart - last.QuadPart) * f,
                        s_rt_made, s_zb_made, s_rt_snaps);
            else
                fprintf(stderr, "[HITCH] %.0f ms at %.1f s, frame %u\n", ms, run_secs(),
                        (unsigned)s_frame);
        }
    }
    last = now;
    s_hitch_skip = 0;
    s_rt_made = s_zb_made = s_rt_snaps = 0;
}

/* RECOMP_HANG_DUMP=<seconds>: when no frame has been presented for that
 * long, prints every thread's host call stack (generated functions are
 * named sub_<guest address>, so the guest's call chain reads off it), then
 * waits for frames to resume before it can fire again. dbghelp is loaded
 * at the dump, so a run without the switch never touches it. */
#include <tlhelp32.h>
#include <dbghelp.h>

static volatile LONG s_hang_frames;
static Nv2aHangHook s_hang_hook;

void nv2a_d3d11_set_hang_hook(Nv2aHangHook fn)
{
    s_hang_hook = fn;
}

typedef BOOL (WINAPI *PfnSymInitialize)(HANDLE, PCSTR, BOOL);
typedef DWORD (WINAPI *PfnSymSetOptions)(DWORD);
typedef BOOL (WINAPI *PfnStackWalk64)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID,
                                      PREAD_PROCESS_MEMORY_ROUTINE64,
                                      PFUNCTION_TABLE_ACCESS_ROUTINE64,
                                      PGET_MODULE_BASE_ROUTINE64,
                                      PTRANSLATE_ADDRESS_ROUTINE64);
typedef BOOL (WINAPI *PfnSymFromAddr)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);

static void hang_dump_threads(void)
{
    HMODULE dh = LoadLibraryA("dbghelp.dll");
    PfnSymInitialize sym_init;
    PfnSymSetOptions sym_opts;
    PfnStackWalk64 walk;
    PfnSymFromAddr from_addr;
    PFUNCTION_TABLE_ACCESS_ROUTINE64 fta;
    PGET_MODULE_BASE_ROUTINE64 gmb;
    HANDLE proc = GetCurrentProcess(), snap;
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    THREADENTRY32 te;
    static int sym_ready;

    if (!dh)
        return;
    sym_init = (PfnSymInitialize)(void *)GetProcAddress(dh, "SymInitialize");
    sym_opts = (PfnSymSetOptions)(void *)GetProcAddress(dh, "SymSetOptions");
    walk = (PfnStackWalk64)(void *)GetProcAddress(dh, "StackWalk64");
    from_addr = (PfnSymFromAddr)(void *)GetProcAddress(dh, "SymFromAddr");
    fta = (PFUNCTION_TABLE_ACCESS_ROUTINE64)(void *)GetProcAddress(dh, "SymFunctionTableAccess64");
    gmb = (PGET_MODULE_BASE_ROUTINE64)(void *)GetProcAddress(dh, "SymGetModuleBase64");
    if (!sym_init || !sym_opts || !walk || !from_addr || !fta || !gmb)
        return;
    if (!sym_ready) {
        sym_opts(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        sym_ready = sym_init(proc, NULL, TRUE) ? 1 : -1;
    }
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        HANDLE th;
        CONTEXT ctx;
        STACKFRAME64 sf;
        int depth;

        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
            continue;
        th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE, te.th32ThreadID);
        if (!th)
            continue;
        if (SuspendThread(th) == (DWORD)-1) {
            CloseHandle(th);
            continue;
        }
        memset(&ctx, 0, sizeof ctx);
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(th, &ctx)) {
            CONTEXT ctx0 = ctx;            /* StackWalk64 unwinds ctx */
            char top[256] = "";
            fprintf(stderr, "[HANG] thread %lu:\n", (unsigned long)te.th32ThreadID);
            memset(&sf, 0, sizeof sf);
            sf.AddrPC.Offset = ctx.Rip;    sf.AddrPC.Mode = AddrModeFlat;
            sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
            sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
            for (depth = 0; depth < 40; depth++) {
                char buf[sizeof(SYMBOL_INFO) + 256];
                SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
                DWORD64 disp = 0;
                if (!walk(IMAGE_FILE_MACHINE_AMD64, proc, th, &sf, &ctx, NULL, fta, gmb, NULL)
                    || !sf.AddrPC.Offset)
                    break;
                memset(buf, 0, sizeof buf);
                si->SizeOfStruct = sizeof(SYMBOL_INFO);
                si->MaxNameLen = 255;
                if (from_addr(proc, sf.AddrPC.Offset, &disp, si)) {
                    fprintf(stderr, "[HANG]   %s+0x%llx\n", si->Name, (unsigned long long)disp);
                    if (depth == 0)
                        snprintf(top, sizeof top, "%s", si->Name);
                } else {
                    fprintf(stderr, "[HANG]   0x%llx\n", (unsigned long long)sf.AddrPC.Offset);
                }
            }
            if (s_hang_hook)
                s_hang_hook(top, &ctx0);
        }
        ResumeThread(th);
        CloseHandle(th);
    }
    CloseHandle(snap);
    if (s_hang_hook)
        s_hang_hook(NULL, NULL);
    fflush(stderr);
}

/* RECOMP_STACK_DUMP=<file>: whenever <file> appears, the same thread
 * stacks are printed and <file> is deleted -- what busy threads are doing. */
static const char *s_stack_dump;

static DWORD WINAPI hang_watch(LPVOID arg)
{
    DWORD secs = (DWORD)(uintptr_t)arg, idle = 0;
    LONG last = s_hang_frames;
    int fired = 0;

    for (;;) {
        Sleep(1000);
        if (s_stack_dump && GetFileAttributesA(s_stack_dump) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA(s_stack_dump);
            fprintf(stderr, "[HANG] on request (frame %ld): thread stacks follow\n",
                    (long)s_hang_frames);
            hang_dump_threads();
        }
        if (!secs)
            continue;
        if (s_hang_frames != last) {
            last = s_hang_frames;
            idle = 0;
            fired = 0;
            continue;
        }
        if (++idle >= secs && !fired) {
            fired = 1;
            fprintf(stderr, "[HANG] no frame for %lu s (frame %ld): thread stacks follow\n",
                    (unsigned long)idle, (long)last);
            hang_dump_threads();
        }
    }
}

static void hang_note_frame(void)
{
    static int started;
    if (!started) {
        const char *e = getenv("RECOMP_HANG_DUMP");
        int secs = e ? atoi(e) : 0;
        started = 1;
        s_stack_dump = getenv("RECOMP_STACK_DUMP");
        if (s_stack_dump && !*s_stack_dump)
            s_stack_dump = NULL;
        if (secs < 0)
            secs = 0;
        if (secs > 0 || s_stack_dump) {
            HANDLE h = CreateThread(NULL, 0, hang_watch, (LPVOID)(uintptr_t)secs, 0, NULL);
            if (h)
                CloseHandle(h);
        }
    }
    InterlockedIncrement(&s_hang_frames);
}

static void be_flip(void)
{
    int i;

    if (!s_dev)
        return;
    hang_note_frame();
    hitch_note();
    present();
    QueryPerformanceCounter(&s_present_end);
    gpu_shot();
    if (s_texpack)
        hd_pump();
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

static const Nv2aBackend s_backend = { be_clear, be_draw, be_flip,
                                        be_program_ready, be_program_check };

int nv2a_d3d11_install(void)
{
    const char *e = getenv("RECOMP_GPU");

    if (!e || _stricmp(e, "d3d11") != 0)
        return 0;
    if ((e = getenv("RECOMP_GPU_SCALE")) != NULL && _stricmp(e, "auto") == 0) {
        /* The smallest whole scale whose height covers the output's
         * (fb_present.c: the window, or the screen when fullscreen), up to
         * 4: a 1080-line screen renders 1440 lines and filters them down. */
        uint32_t ow = 0, oh = 0;
        xbox_DisplayOutputSize(&ow, &oh);
        s_scale = (oh + 479u) / 480u;
        s_scale = s_scale < 1 ? 1u : s_scale > 4 ? 4u : s_scale;
        fprintf(stderr, "  [GPU-D3D11] resolution scale auto: %u for a %ux%u output\n",
                s_scale, ow, oh);
    } else if (e != NULL) {
        int v = atoi(e);
        s_scale = v < 1 ? 1u : v > 8 ? 8u : (uint32_t)v;
    }
    s_wide = (e = getenv("RECOMP_VIDEO_WIDESCREEN")) != NULL && strcmp(e, "1") == 0;
    s_hor_plus = s_wide && (e = getenv("RECOMP_VIDEO_HOR_PLUS")) != NULL && e[0] == '1';
    s_sy = s_scale;
    s_sx = s_wide ? (4u * s_scale + 1u) / 3u : s_scale;    /* nearest to 4/3 */
    if ((e = getenv("RECOMP_GPU_FILTER")) != NULL)
        s_filter_override = (e[0] == 'p' || e[0] == 'P') ? 1 : (e[0] == 'a' || e[0] == 'A') ? 2 : 0;
    s_edge_clamp = !((e = getenv("RECOMP_GPU_SPRITE_CLAMP")) != NULL && e[0] == '0');
    if ((e = getenv("RECOMP_GPU_ANISO")) != NULL) {
        int v = atoi(e);
        s_aniso = v < 2 ? 0u : v > 16 ? 16u : (UINT)v;
    }
    /* RECOMP_GPU_AA: off, smaa, post, msaa2/msaa4/msaa8, or msaaN+smaa/+post. */
    if ((e = getenv("RECOMP_GPU_AA")) != NULL) {
        const char *m = strstr(e, "msaa");
        if (!m) m = strstr(e, "MSAA");
        if (m) {
            int v = atoi(m + 4);
            s_msaa = v >= 8 ? 8u : v >= 4 ? 4u : v >= 2 ? 2u : 1u;
        }
        s_post_aa = (strstr(e, "smaa") || strstr(e, "SMAA")) ? POST_SMAA
                  : (strstr(e, "post") || strstr(e, "POST")) ? POST_EDGE : 0;
    }
    /* The output pass (s_hlsl_final). */
    if ((e = getenv("RECOMP_GPU_SHARPEN")) != NULL && atoi(e) > 0)
        s_sharpen = (atoi(e) > 100 ? 100 : atoi(e)) / 100.0f;
    if ((e = getenv("RECOMP_GPU_CRT")) != NULL)
        s_crt = !_stricmp(e, "curved") ? 2 : (!_stricmp(e, "flat") || !_stricmp(e, "on")
                                              || !strcmp(e, "1")) ? 1 : 0;
    s_hdr_want = (e = getenv("RECOMP_GPU_HDR")) != NULL && e[0] == '1';
    if ((e = getenv("RECOMP_GPU_HDR_PAPER_WHITE")) != NULL && atoi(e) >= 80)
        s_hdr_white = (float)atoi(e);
    if ((e = getenv("RECOMP_GPU_HDR_PEAK")) != NULL && atoi(e) > 0)
        s_hdr_peak = (float)atoi(e);
    if (s_sharpen > 0.0f || s_crt || s_hdr_want)
        fprintf(stderr, "  [GPU-D3D11] output: sharpening %.0f%%, CRT %s, HDR %s\n",
                s_sharpen * 100.0f, s_crt == 2 ? "curved" : s_crt ? "flat" : "off",
                s_hdr_want ? "asked" : "off");
    s_texpack = tex_pack_init();
    tex_pack_set_prepare(hd_prepare);
    s_cull = !((e = getenv("RECOMP_GPU_CULL")) != NULL && e[0] == '0');
    s_poly_offset = !((e = getenv("RECOMP_GPU_POLY_OFFSET")) != NULL && e[0] == '0');
    s_blend_zbias = (e = getenv("RECOMP_GPU_BLEND_ZBIAS")) != NULL ? (float)atof(e) : 0.0f;
    s_volume_zbias = (e = getenv("RECOMP_GPU_VOLUME_ZBIAS")) != NULL ? (float)atof(e) : 0.0f;
    s_screen_offset = (e = getenv("RECOMP_GPU_SCREEN_OFFSET")) != NULL ? (float)atof(e) : 0.0f;
    if ((e = getenv("RECOMP_GPU_WINDOW_CLIP")) != NULL && e[0] == '0')
        s_window_clip = 0;
    if ((e = getenv("RECOMP_VIDEO_HOR_PLUS_FRAME")) != NULL && e[0] == '0')
        s_hp_frame = 0;
    s_pick_black = (e = getenv("RECOMP_GPU_PICK")) != NULL && strcmp(e, "black") == 0;
    if (!s_pick_black && (e = getenv("RECOMP_GPU_PICK")) != NULL && sscanf(e, "%d,%d,%d,%d", &s_pick[0], &s_pick[1], &s_pick[2], &s_pick[3]) < 2)
        s_pick[0] = -1;
    s_vsync = (e = getenv("RECOMP_PRESENT_VSYNC")) != NULL && e[0] == '1';
    xbox_FramebufferWindowSetExternalPresent(1);
    nv2a_backend_register_with_present_sync(&s_backend, be_present_sync);
    fprintf(stderr, "  [GPU-D3D11] NV2A back end registered (scale %ux%u%s, AA MSAA %ux%s)\n",
            s_sx, s_sy, s_wide ? " anamorphic 16:9" : "", s_msaa, s_post_aa == POST_SMAA ? " + SMAA"
                                      : s_post_aa ? " + edge smoothing" : "");
    return 1;
}

#endif /* _WIN32 */
