/*
 * NV2A vertex program -> HLSL. See nv2a_vsh_hlsl.h.
 *
 * A straight translation of the interpreter (src/kernel/nv2a_vsh_interp.c,
 * the decoded form: dec_program / vsh_run_decoded), instruction by
 * instruction, with the same rules:
 *  - each instruction reads all its sources before either unit writes;
 *  - temps R0..R11 and oPos (R12) start at 0, and reads of temps 13-15 read
 *    R0; colour outputs start at (0,0,0,1), texture coordinates too;
 *  - an ILU op paired with a MAC op writes R1, whatever the temp field says;
 *  - ARL writes only a0 (floor(x + 0.001)); a relative constant read outside
 *    c[0..191] reads c[0];
 *  - run_mac/run_ilu's arithmetic, including RCP of 0 = +inf, RCC's clamps,
 *    LOG of 0 and LIT's exponent clamp.
 * Writes to c[] are not translated: the executor keeps programs that make
 * them (_CXT_WRITE_EN) on the CPU.
 *
 * Inputs are fetched by hand from a ByteAddressBuffer of the guest's own
 * vertex bytes rather than through an input layout: NV2A formats with no
 * DXGI equivalent (three shorts, packed 11:11:10, D3DCOLOR at any size), and
 * unaligned elements, all come out as fetch_attr reads them.
 *
 * GPU arithmetic is not bit-for-bit the CPU's (MAD may fuse; DP4 is one
 * instruction; divides go through a reciprocal), so the results agree to a
 * few ulps rather than exactly. RECOMP_GPU_VSH_CHECK measures it.
 */
#include "nv2a_vsh_hlsl.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char  *buf;
    size_t cap, len;
    int    over;
} Out;

static void put(Out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->over)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->cap - o->len)
        o->over = 1;
    else
        o->len += (size_t)n;
}

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

static const char k_prelude[] =
"cbuffer Draw : register(b0) { float4 g_vp; float4 g_pad_[39]; float4 g_ws; };\n"
"cbuffer VshC : register(b2) { float4 C[192]; };\n"
"cbuffer VshD : register(b3) { uint4 g_at[16]; float4 g_imm[16]; float4 g_aa;\n"
"                              float4 g_fog; uint4 g_fogm; };\n"
"ByteAddressBuffer VB : register(t8);\n"
"uint lda(uint a) { return VB.Load(a); }\n"
"uint ldu(uint a) {\n"
"  uint s = (a & 3u) * 8u; uint2 d = VB.Load2(a & ~3u);\n"
"  return s != 0u ? (d.x >> s) | (d.y << (32u - s)) : d.x;\n"
"}\n"
"float4 rdc(int i) { return C[(uint)i < 192u ? i : 0]; }\n"
"static const float INF = asfloat(0x7F800000u);\n"
"float4 sp(float f) { return float4(f, f, f, f); }\n"
/* The executor's arithmetic to the bit, for positions: JSRF's menus stack
 * coplanar layers whose depth test is decided by the last bit of z, and they
 * draw right only as the CPU rounds. Two things differ on a GPU even with
 * `precise`: the driver fuses a multiply into the add after it (one rounding
 * where the CPU has two), and division is good to 2.5 ulp, not 0.5.
 *  m_: the product, rounded on its own -- an integer OR with g_fogm.z (always
 *      0, but not to the driver) stands between it and any add;
 *  d_: the quotient correctly rounded -- the hardware's, moved to whichever
 *      neighbour leaves the smallest remainder, worked exactly in double (a
 *      product of two floats is exact there). */
"float m_(float a, float b) { return asfloat(asuint(a * b) | g_fogm.z); }\n"
"float4 m4_(float4 a, float4 b) { return asfloat(asuint(a * b) | g_fogm.zzzz); }\n"
/* da_: |x| of a double by its sign bit. fxc folds abs() -- and squares,
 * which it recognises -- into an abs operand modifier that double opcodes
 * may not carry: an internal compiler error. */
"double da_(double x) { uint lo, hi; asuint(x, lo, hi); return asdouble(lo, hi & 0x7FFFFFFFu); }\n"
"float d_(float a, float b) {\n"
"  float q = a / b;\n"
"  if (q == 0.0 || isinf(q) || isnan(q)) return q;\n"
"  double da = a, db = b;\n"
"  [unroll] for (int k = 0; k < 2; k++) {\n"
"    float lo = asfloat(asuint(q) - 1u), hi = asfloat(asuint(q) + 1u);\n"
"    double e = da - (double)q * db, el = da - (double)lo * db, eh = da - (double)hi * db;\n"
"    e = da_(e); el = da_(el); eh = da_(eh);\n"
"    if (el < e && el <= eh) q = lo; else if (eh < e) q = hi;\n"
"  }\n"
"  return q;\n"
"}\n"
/* s_: sqrt correctly rounded the same way (the candidate whose square is
 * nearest x; a float squared is exact in double). */
"float s_(float x) {\n"
"  float r = sqrt(x);\n"
"  if (r == 0.0 || isinf(r) || isnan(r)) return r;\n"
"  double dx = x;\n"
"  float lo = asfloat(asuint(r) - 1u), hi = asfloat(asuint(r) + 1u);\n"
"  double e = (double)r * r - dx, el = (double)lo * lo - dx, eh = (double)hi * hi - dx;\n"
"  e = da_(e); el = da_(el); eh = da_(eh);\n"
"  if (el < e && el <= eh) r = lo; else if (eh < e) r = hi;\n"
"  return r;\n"
"}\n"
/* MIN and MAX as the interpreter's compare-and-pick, through the bits: fxc
 * turns (a < b) ? a : b into a min instruction, which may give +0 for
 * min(+0, -0) where the pick gives -0. MAX keeps b on a tie, as the
 * interpreter does (MSVC compiles its compare to maxss). */
"float4 pick(bool4 t, float4 a, float4 b) {\n"
"  uint4 k = t ? 0xFFFFFFFFu : 0u;\n"
"  return asfloat((asuint(a) & k) | (asuint(b) & ~k));\n"
"}\n"
"float rcp_(float x) { return x == 0.0 ? INF : d_(1.0, x); }\n"
"float rcc_(float x) {\n"
"  float f = x == 0.0 ? asfloat(0x7F800000u | (asuint(x) & 0x80000000u)) : d_(1.0, x);\n"
"  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
"  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
"  return f;\n"
"}\n"
"float4 exp_(float x) { float fl = floor(x); return float4(exp2(fl), x - fl, exp2(x), 1.0); }\n"
"float4 log_(float x) {\n"
"  float ax = asfloat(asuint(x) & 0x7FFFFFFFu);\n"   /* not abs(): see da_ */
"  if (ax == 0.0) return float4(-INF, 1.0, -INF, 1.0);\n"
"  float e = (float)((int)((asuint(ax) >> 23) & 255u) - 127);\n" /* floor(log2), exactly */
"  return float4(e, d_(ax, exp2(e)), log2(ax), 1.0);\n"
"}\n"
"float pow_(float b, float e) {\n"           /* b >= 0, as LIT passes it */
"  if (b == 0.0) return e > 0.0 ? 0.0 : (e < 0.0 ? INF : 1.0);\n"
"  return exp2(e * log2(b));\n"
"}\n"
"float4 lit_(float4 c) {\n"
"  float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;\n"
"  float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w);\n"
"  return float4(1.0, nl, c.x > 0.0 ? pow_(nh, p) : 0.0, 1.0);\n"
"}\n"
/* nv2a_pb_exec.c fog_factor. */
"float fog_(float d) {\n"
"  uint m = g_fogm.y; float f;\n"
"  if (g_fogm.x == 0u) return 1.0;\n"
"  if (isinf(d)) return (m == 0x801u || m == 0x802u || m == 0x803u) ? 0.0 : 1.0;\n"
"  if (m == 0x800u || m == 0x802u) f = g_fog.x + exp2(d * g_fog.y * 16.0) - 1.5;\n"
"  else if (m == 0x801u || m == 0x803u)\n"
"    f = g_fog.x + exp2(-d * d * g_fog.y * g_fog.y * 32.0) - 1.5;\n"
"  else f = g_fog.x + d * g_fog.y - 1.0;\n"
"  if (m == 0x802u || m == 0x803u || m == 0x804u) f = abs(f);\n"
"  if (isnan(f)) f = 1.0;\n"
"  return saturate(f);\n"
"}\n"
"struct PI { float4 p : SV_Position; float4 c0 : COLOR0; float4 c1 : COLOR1;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2;\n"
"  float4 t3 : TEXCOORD3; float fog : TEXCOORD4; float wz : TEXCOORD5;\n"
"  nointerpolation float4 b0 : BOX0; nointerpolation float4 b1 : BOX1;\n"   /* nv2a_d3d11.c gs */
"  nointerpolation float4 b2 : BOX2; nointerpolation float4 b3 : BOX3;\n"
"  float2 cd : SV_ClipDistance0; };\n"
"struct CO { float4 p : TEXCOORD0; float4 c0 : TEXCOORD1; float4 c1 : TEXCOORD2;\n"
"  float4 t0 : TEXCOORD3; float4 t1 : TEXCOORD4; float4 t2 : TEXCOORD5;\n"
"  float4 t3 : TEXCOORD6; float4 f : TEXCOORD7; };\n";

/* What the vertex looks like after the program, as program_output_fixup and
 * backend_from_xf leave it, then (vs) the back end's transform to clip
 * space -- the same as s_hlsl's vs() for an unclipped vertex -- with the
 * executor's two clip planes (raster_xf_clipped: w = 1e-3, and the near
 * plane z = c[59].z) as clip distances. */
static const char k_program_tail[] =
"  if ((P.w == 0.0 || isinf(P.w)) && asuint(P.w) < 0x80000000u) P.w = 1.0;\n"
"  P.x *= g_aa.x; P.y *= g_aa.y;\n"
"  D0 = saturate(o3); D1 = saturate(o4);\n"
"  T0 = o9; T1 = o10; T2 = o11; T3 = o12;\n"
"  F = fog_(o5.x);\n"
"}\n";

/* `precise`: every operation that feeds the position, in run() too, is done
 * as written -- no fused multiply-adds, no reordering. JSRF draws decals
 * (sidewalk tiles, shadows) as a second pass over the same triangles with a
 * depth test that needs the same z to the bit; two shaders for the same
 * position (different attribute formats, fixed-function against a program)
 * otherwise round differently and the decal loses to the surface under it.
 *
 * z is not clamped here: clip space has to stay linear across the triangle,
 * and for a vertex behind the eye (w < 0) or past zmax a per-vertex saturate
 * bends the depth plane -- differently for the ground and for the decal mesh
 * over it, which then loses near the camera. The rasteriser runs with depth
 * clip off, so the depth is clamped per pixel, as the NV2A does. */
static const char k_entries[] =
"PI vs(uint id : SV_VertexID) {\n"
"  PI o; precise float4 P;\n"
"  run(id, P, o.c0, o.c1, o.t0, o.t1, o.t2, o.t3, o.fog);\n"
"  float w = P.w;\n"
"  float2 ndc = P.xy * g_vp.xy + float2(-1.0, 1.0) + g_ws.zw;\n"
"  ndc.x = (ndc.x - g_ws.y) * g_ws.x + g_ws.y;\n"
"  float z = (g_vp.w - P.z) * g_vp.z;\n"   /* reversed: see nv2a_d3d11.c zb_get */
"  precise float4 p = float4(ndc * w, z * w, w);\n"
"  o.p = p; o.wz = w;\n"
"  o.b0 = o.b1 = o.b2 = o.b3 = float4(1e30, 1e30, -1e30, -1e30);\n"
"  o.cd = float2(w - 1e-3, g_aa.z != 0.0 ? P.z * w - C[59].z * w : 1.0);\n"
"  return o;\n"
"}\n"
"CO vs_check(uint id : SV_VertexID) {\n"
"  CO o; float f; precise float4 P;\n"   /* as vs, so it checks vs's arithmetic */
"  run(id, P, o.c0, o.c1, o.t0, o.t1, o.t2, o.t3, f);\n"
"  o.p = P;\n"
"  o.f = float4(f, 0.0, 0.0, 0.0);\n"
"  return o;\n"
"}\n";

/* The fixed-function unit: nv2a_pb_exec.c ffp_vertex and lit_color, with
 * their arithmetic in their order. Inputs: v0 position, v2 normal, v3
 * colour, v9-v12 texture coordinates (the executor has already picked the
 * streams). Key bits: NV2A_VSH_FFP_LIT -- lighting on with a normal array;
 * the colour stream is "there" (lit_color's have_vc) when it is an array. */
static const char k_ffp_prelude[] =
"cbuffer Ffp : register(b4) {\n"
"  float4 f_m[4]; float4 f_mv[4]; float4 f_amb; uint4 f_l;\n"
"  float4 f_la[8]; float4 f_ld[8]; float4 f_dir[8]; float4 f_pos[8]; float4 f_att[8];\n"
"};\n"
"float4 ffp_lit(float4 pos, float4 nrm, bool have_vc, float4 vc) {\n"
"  float3 e, n, o; uint mask = f_l.x, cm = f_l.y;\n"
"  [unroll] for (uint r = 0; r < 3; r++) {\n"
"    e[r] = f_mv[r].x * pos.x + f_mv[r].y * pos.y + f_mv[r].z * pos.z + f_mv[r].w;\n"
"    n[r] = f_mv[r].x * nrm.x + f_mv[r].y * nrm.y + f_mv[r].z * nrm.z;\n"
"  }\n"
"  float len = sqrt(n.x * n.x + n.y * n.y + n.z * n.z);\n"
"  if (len > 1e-8) n /= len;\n"
"  if (f_l.z != 0u && n.x * e.x + n.y * e.y + n.z * e.z > 0.0) n = -n;\n"
"  o = f_amb.rgb;\n"
"  [loop] for (uint i = 0; i < 8u; i++) {\n"
"    uint kind = (mask >> (2u * i)) & 3u; float3 l; float att = 1.0;\n"
"    if (kind == 0u) continue;\n"
"    if (kind == 1u) {\n"
"      l = f_dir[i].xyz;\n"
"    } else {\n"
"      l = f_pos[i].xyz - e;\n"
"      float d = sqrt(l.x * l.x + l.y * l.y + l.z * l.z);\n"
"      if (d > f_pos[i].w && f_pos[i].w > 0.0) continue;\n"
"      if (d > 1e-8) l /= d;\n"
"      att = f_att[i].x + f_att[i].y * d + f_att[i].z * d * d;\n"
"      att = att > 1e-8 ? 1.0 / att : 1.0;\n"
"    }\n"
"    float ndl = n.x * l.x + n.y * l.y + n.z * l.z;\n"
"    if (ndl < 0.0) ndl = 0.0;\n"
"    float3 amb = f_la[i].rgb, dif = f_ld[i].rgb;\n"
"    if (have_vc && ((cm >> 2) & 3u) == 1u) amb *= vc.rgb;\n"
"    if (have_vc && ((cm >> 4) & 3u) == 1u) dif *= vc.rgb;\n"
"    o += att * (amb + dif * ndl);\n"
"  }\n"
"  float a = (have_vc && ((cm >> 4) & 3u) == 1u) ? vc.a : f_amb.w;\n"
"  return saturate(float4(o, a));\n"
"}\n";

static void emit_ffp_body(Out *o, const uint32_t attr_key[16], uint32_t ffp)
{
    int have_vc = NV2A_VSH_KEY_MODE(attr_key[3]) == 1;

    /* A vertex at w = 0 has no image: ffp_vertex fails it, which drops the
     * executor's whole batch. Here only that vertex's triangles go (NaN). */
    put(o, "  float4 clip;\n"
           "  [unroll] for (uint r = 0; r < 4; r++)\n"
           "    clip[r] = m_(f_m[r].x, v0.x) + m_(f_m[r].y, v0.y) + m_(f_m[r].z, v0.z)\n"
           "            + m_(f_m[r].w, v0.w);\n"
           "  float w = clip.w;\n"
           "  if (abs(w) <= 1e-6) w = asfloat(0x7FC00000u);\n"
           "  P = float4(m_(d_(clip.x, w) + C[59].x, g_aa.x), m_(d_(clip.y, w) + C[59].y, g_aa.y),\n"
           "             d_(clip.z, w) + C[59].z, w);\n");
    if (ffp & NV2A_VSH_FFP_LIT)
        put(o, "  D0 = ffp_lit(v0, v2, %s, v3);\n", have_vc ? "true" : "false");
    else if (have_vc)
        put(o, "  D0 = saturate(v3);\n");
    else
        put(o, "  D0 = float4(1.0, 1.0, 1.0, 1.0);\n");
    put(o, "  D1 = 0;\n"
           "  T0 = v9; T1 = v10; T2 = v11; T3 = v12;\n"
           "  F = fog_(0.0);\n"
           "}\n");
}

/* fetch_attr, for input a. */
static void emit_fetch(Out *o, uint32_t a, uint32_t key)
{
    uint32_t type = NV2A_VSH_KEY_TYPE(key), size = NV2A_VSH_KEY_SIZE(key), i;
    const char *ld = NV2A_VSH_KEY_ALIGNED(key) ? "lda" : "ldu";
    static const char comp[] = "xyzw";

    switch (NV2A_VSH_KEY_MODE(key)) {
    case 2:
        put(o, "  float4 v%u = g_imm[%u];\n", a, a);
        return;
    case 1:
        break;
    default:
        put(o, "  float4 v%u = float4(z0, z0, z0, z1);\n", a);
        return;
    }
    put(o, "  float4 v%u = float4(z0, z0, z0, z1);\n"
           "  uint ad%u = g_at[%u].x + id * g_at[%u].y;\n", a, a, a, a);
    if (size > 4)
        size = 4;
    switch (type) {
    case 0:                                         /* D3DCOLOR: B,G,R,A bytes */
        put(o, "  { uint d = %s(ad%u); v%u = float4(d_((d >> 16) & 255u, 255.0),"
               " d_((d >> 8) & 255u, 255.0), d_(d & 255u, 255.0), d_(d >> 24, 255.0)); }\n",
            ld, a, a);
        break;
    case 2:                                         /* float */
        for (i = 0; i < size; i++)
            put(o, "  v%u.%c = asfloat(%s(ad%u + %uu));\n", a, comp[i], ld, a, 4 * i);
        break;
    case 4:                                         /* unsigned byte, normalised */
        for (i = 0; i < size; i++)
            put(o, "  v%u.%c = d_((float)(ldu(ad%u + %uu) & 255u), 255.0);\n", a, comp[i], a, i);
        break;
    case 1:                                         /* signed short, normalised */
    case 5:                                         /* signed short */
        for (i = 0; i < size; i++)
            put(o, type == 1 ? "  v%u.%c = d_((float)((int)(ldu(ad%u + %uu) << 16) >> 16), 32767.0);\n"
                             : "  v%u.%c = (float)((int)(ldu(ad%u + %uu) << 16) >> 16);\n",
                a, comp[i], a, 2 * i);
        break;
    case 6:                                         /* packed 11:11:10 */
        put(o, "  { uint d = %s(ad%u); v%u.x = d_((float)((int)(d << 21) >> 21), 1023.0);\n"
               "    v%u.y = d_((float)((int)(d << 10) >> 21), 1023.0);"
               " v%u.z = d_((float)((int)d >> 22), 511.0); }\n", ld, a, a, a, a);
        break;
    default:                                        /* the executor keeps these */
        break;
    }
}

static void mask_str(uint32_t m, char *s)
{
    int k = 0;
    if (m & 8) s[k++] = 'x';
    if (m & 4) s[k++] = 'y';
    if (m & 2) s[k++] = 'z';
    if (m & 1) s[k++] = 'w';
    s[k] = 0;
}

/* Source `which` (0 A, 1 B, 2 C) as an expression: nv2a_vsh_interp.c dec_src. */
static void src_expr(const uint32_t *ins, int which, char *s, size_t cap)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg, c = field(ins, 1, 13, 8);
    char base[48];

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(base, sizeof base, "R%u", reg <= 12 ? reg : 0u);
    else if (mux == 2)
        snprintf(base, sizeof base, "v%u", field(ins, 1, 9, 4));
    else if (field(ins, 3, 1, 1))
        snprintf(base, sizeof base, "rdc(a0 + %u)", c);
    else
        snprintf(base, sizeof base, "C[%u]", c < 192 ? c : 0u);
    snprintf(s, cap, "%s%s.%c%c%c%c", neg ? "-" : "", base, sw[(swz >> 6) & 3],
             sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
}

static const char *const k_mac_expr[16] = {
    "float4(0.0, 0.0, 0.0, 0.0)",                                   /* nop */
    "a",                                                            /* mov */
    "m4_(a, b)",
    "a + c",
    "m4_(a, b) + c",
    "sp(m_(a.x, b.x) + m_(a.y, b.y) + m_(a.z, b.z))",               /* dp3 */
    "sp(m_(a.x, b.x) + m_(a.y, b.y) + m_(a.z, b.z) + b.w)",         /* dph */
    "sp(m_(a.x, b.x) + m_(a.y, b.y) + m_(a.z, b.z) + m_(a.w, b.w))", /* dp4 */
    "float4(1.0, a.y * b.y, a.z, b.w)",                             /* dst */
    "pick(a < b, a, b)",                                            /* min */
    "pick(a > b, a, b)",                                            /* max */
    "(a < b) ? float4(1.0, 1.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0)",  /* slt */
    "(a >= b) ? float4(1.0, 1.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0)", /* sge */
    "a",                                                            /* arl */
    "a", "a",
};

static const char *const k_ilu_expr[8] = {
    "float4(0.0, 0.0, 0.0, 0.0)",
    "c",
    "sp(rcp_(c.x))",
    "sp(rcc_(c.x))",
    "sp(d_(1.0, s_(abs(c.x))))",
    "exp_(c.x)",
    "log_(c.x)",
    "lit_(c)",
};

static void emit_instruction(Out *o, const uint32_t *ins)
{
    uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
    uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
    uint32_t tdst = field(ins, 3, 20, 4), it = mac ? 1u : tdst;
    uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
    int reads_a = mac != 0;
    int reads_b = mac == 2 || (mac >= 4 && mac <= 12);
    int reads_c = mac == 3 || mac == 4 || ilu != 0;
    char a[64], b[64], c[64], m[8];

    if (!mac || mac == 13)
        mac_mask = 0;
    if (!ilu)
        ilu_mask = 0;
    src_expr(ins, 0, a, sizeof a);
    src_expr(ins, 1, b, sizeof b);
    src_expr(ins, 2, c, sizeof c);
    put(o, "  { float4 a = %s, b = %s, c = %s;\n",
        reads_a ? a : "0.0", reads_b ? b : "0.0", reads_c ? c : "0.0");
    put(o, "    float4 m = %s, i = %s;\n", k_mac_expr[mac], k_ilu_expr[ilu]);
    if (mac == 13)
        put(o, "    a0 = (int)floor(a.x + 0.001);\n");
    if (mac_mask && tdst <= 12) {
        mask_str(mac_mask, m);
        put(o, "    R%u.%s = m.%s;\n", tdst, m, m);
    }
    if (ilu_mask && it <= 12) {
        mask_str(ilu_mask, m);
        put(o, "    R%u.%s = i.%s;\n", it, m, m);
    }
    if (omask && field(ins, 3, 11, 1)) {
        const char *src = field(ins, 3, 2, 1) ? "i" : "m";
        mask_str(omask, m);
        if (oaddr == 0)
            put(o, "    R12.%s = %s.%s;\n", m, src, m);
        else if (oaddr == 3 || oaddr == 4 || oaddr == 5 || (oaddr >= 9 && oaddr <= 12))
            put(o, "    o%u.%s = %s.%s;\n", oaddr, m, src, m);
        /* o1, o2, o6-o8 (unused by the rasteriser) and c[] writes: dropped. */
    }
    put(o, "  }\n");
}

size_t nv2a_vsh_hlsl(const uint32_t (*program)[4], uint32_t n,
                     const uint32_t attr_key[16], uint32_t ffp,
                     char *buf, size_t cap)
{
    Out o;
    uint32_t i;

    if (!cap)
        return 0;
    o.buf = buf; o.cap = cap; o.len = 0; o.over = 0;
    buf[0] = 0;
    put(&o, "%s", k_prelude);
    if (ffp & NV2A_VSH_FFP)
        put(&o, "%s", k_ffp_prelude);
    put(&o, "void run(uint id, out float4 P, out float4 D0, out float4 D1,\n"
            "         out float4 T0, out float4 T1, out float4 T2, out float4 T3,\n"
            "         out float F) {\n"
            /* Zeros the program can read -- the temps' starting values,
             * absent inputs and components an array does not carry -- are
             * a zero the compiler cannot see (g_aa.w is always 0): fxc
             * folds -(0.0) to +0, and the interpreter's -0 from negating
             * one decides oPos.w = -0 (behind the eye) against +0 (w = 1,
             * drawn), and RCC's clamp sign. The absent inputs' w of 1 is
             * hidden the same way: fxc folds LOG of a literal 1 to an
             * exponent of +0 whose negation it then also takes as +0. */
            "  float z0 = g_aa.w, z1 = 1.0 + z0;\n");
    for (i = 0; i < 16; i++)
        if (attr_key[i] & NV2A_VSH_KEY_USED)
            emit_fetch(&o, i, attr_key[i]);
    if (ffp & NV2A_VSH_FFP) {
        emit_ffp_body(&o, attr_key, ffp);
        put(&o, "%s", k_entries);
        return o.over ? 0 : o.len;
    }
    put(&o, "  float4 R0 = z0.xxxx, R1 = R0, R2 = R0, R3 = R0, R4 = R0, R5 = R0;\n"
            "  float4 R6 = R0, R7 = R0, R8 = R0, R9 = R0, R10 = R0, R11 = R0, R12 = R0;\n"
            "  float4 o3 = float4(0.0, 0.0, 0.0, 1.0), o4 = o3, o5 = 0;\n"
            "  float4 o9 = o3, o10 = o3, o11 = o3, o12 = o3;\n"
            "  int a0 = 0;\n");
    for (i = 0; i < n; i++)
        emit_instruction(&o, program[i]);
    put(&o, "  P = R12;\n%s%s", k_program_tail, k_entries);
    return o.over ? 0 : o.len;
}
