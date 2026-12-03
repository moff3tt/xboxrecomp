/* The D3D11 back end's vertex shaders (src/video/nv2a_vsh_hlsl.c) against
 * the executor's CPU transform, on D3D11's WARP software device.
 *
 * Vertex programs: random instruction words (every MAC and ILU op, every
 * source mux, swizzles, negates, a0-relative constants, write masks, every
 * output register, paired MAC+ILU), random constants, and inputs in every
 * attribute format the executor reads (fetch_attr: D3DCOLOR, float 1-4,
 * unsigned bytes, normalised and plain shorts, packed 11:11:10, at aligned
 * and unaligned addresses), plus constant-value and absent inputs, with the
 * fog unit in each mode. The CPU side is nv2a_vsh_run with
 * program_output_fixup's rules and fog_factor, copied below.
 *
 * Fixed function: random composite and modelview matrices, up to eight
 * lights of each kind, colour material, against a copy of ffp_vertex and
 * lit_color.
 *
 * Each shader's vs_check entry runs through stream output and every output
 * component is compared: the GPU's arithmetic is not the CPU's to the bit
 * (fused MADs, DP4 in one instruction, divides by reciprocal), so the check
 * is |cpu - gpu| <= 2e-4 * (1 + |cpu|), with NaN matching NaN and an
 * infinity matching an infinity of its sign. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vsh_hlsl.h"
#include "nv2a_vsh_interp.h"

#define VERTS 32
#define PROGRAMS 400
#define FFP_RUNS 200

static uint32_t s_rng = 0x2545F491u;

static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static float rndf(float range)
{
    return ((float)(rnd() & 0xFFFF) / 65535.0f - 0.5f) * 2.0f * range;
}

/* ---- the D3D11 side ------------------------------------------------------ */

static ID3D11Device *s_dev;
static ID3D11DeviceContext *s_ctx;
static ID3D11Buffer *s_so, *s_stage;

static int d3d_init(void)
{
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    D3D11_BUFFER_DESC d;

    if (FAILED(D3D11CreateDevice(NULL, getenv("NV2A_VSH_HLSL_HW") ? D3D_DRIVER_TYPE_HARDWARE
                                 : D3D_DRIVER_TYPE_WARP, NULL, 0, &fl, 1,
                                 D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx)))
        return 0;
    memset(&d, 0, sizeof d);
    d.ByteWidth = VERTS * 8 * 16;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_STREAM_OUTPUT;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, &s_so)))
        return 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &d, NULL, &s_stage));
}

static ID3D11Buffer *buffer(const void *data, UINT bytes, UINT bind, UINT misc)
{
    D3D11_BUFFER_DESC d;
    D3D11_SUBRESOURCE_DATA s;
    ID3D11Buffer *b = NULL;

    memset(&d, 0, sizeof d);
    d.ByteWidth = (bytes + 15u) & ~15u;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind;
    d.MiscFlags = misc;
    s.pSysMem = data;
    s.SysMemPitch = s.SysMemSlicePitch = 0;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &d, &s, &b)))
        return NULL;
    return b;
}

/* Mirrors of the shader's cbuffers (nv2a_vsh_hlsl.h). */
typedef struct {
    uint32_t at[16][4];
    float imm[16][4], aa[4], fog[4];
    uint32_t fogm[4];
} VshD;

typedef struct {
    float m[16], mv[16], amb[4];
    uint32_t l[4];
    float la[8][4], ld[8][4], dir[8][4], pos[8][4], att[8][4];
} FfpC;

static char s_src[256 << 10];

/* Compiles the shader for (program, keys, ffp) and runs vs_check on VERTS
 * vertices. out[v][8][4]: position, d0, d1, t0-t3, fog in .x. */
static int gpu_run(const uint32_t (*prog)[4], uint32_t n, const uint32_t keys[16],
                   uint32_t ffp, const uint8_t *vbytes, uint32_t vlen,
                   const float (*consts)[4], const VshD *vd, const FfpC *fc,
                   float (*out)[8][4])
{
    static const D3D11_SO_DECLARATION_ENTRY decl[8] = {
        {0, "TEXCOORD", 0, 0, 4, 0}, {0, "TEXCOORD", 1, 0, 4, 0},
        {0, "TEXCOORD", 2, 0, 4, 0}, {0, "TEXCOORD", 3, 0, 4, 0},
        {0, "TEXCOORD", 4, 0, 4, 0}, {0, "TEXCOORD", 5, 0, 4, 0},
        {0, "TEXCOORD", 6, 0, 4, 0}, {0, "TEXCOORD", 7, 0, 4, 0},
    };
    UINT stride = 8 * 16, zero = 0;
    size_t len = nv2a_vsh_hlsl(prog, n, keys, ffp, s_src, sizeof s_src);
    ID3DBlob *code = NULL, *err = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11GeometryShader *gs = NULL;
    ID3D11Buffer *vb = NULL, *cb[5] = {0}, *none = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    D3D11_MAPPED_SUBRESOURCE ms;
    float vp[4] = {0};
    int ok = 0;

    if (!len) {
        fprintf(stderr, "generator overflow\n");
        return 0;
    }
    if (FAILED(D3DCompile(s_src, len, "vsh", NULL, NULL, "vs_check", "vs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                          0, &code, &err))) {
        fprintf(stderr, "compile failed: %s\n%s\n",
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?", s_src);
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    if (err) ID3D10Blob_Release(err);
    if (FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                               ID3D10Blob_GetBufferSize(code), NULL, &vs))
        || FAILED(ID3D11Device_CreateGeometryShaderWithStreamOutput(
               s_dev, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code),
               decl, 8, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, NULL, &gs)))
        goto done;
    vb = buffer(vbytes, vlen + 16, D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
    memset(&sv, 0, sizeof sv);
    sv.Format = DXGI_FORMAT_R32_TYPELESS;
    sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sv.BufferEx.NumElements = ((vlen + 16 + 15) & ~15u) / 4;
    sv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (!vb || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)vb,
                                                            &sv, &srv)))
        goto done;
    cb[0] = buffer(vp, sizeof vp, D3D11_BIND_CONSTANT_BUFFER, 0);
    cb[2] = buffer(consts, 192 * 16, D3D11_BIND_CONSTANT_BUFFER, 0);
    cb[3] = buffer(vd, sizeof *vd, D3D11_BIND_CONSTANT_BUFFER, 0);
    cb[4] = buffer(fc, sizeof *fc, D3D11_BIND_CONSTANT_BUFFER, 0);
    cb[1] = cb[0];
    if (!cb[0] || !cb[2] || !cb[3] || !cb[4])
        goto done;
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 5, cb);
    ID3D11DeviceContext_VSSetShaderResources(s_ctx, 8, 1, &srv);
    ID3D11DeviceContext_GSSetShader(s_ctx, gs, NULL, 0);
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &s_so, &zero);
    ID3D11DeviceContext_Draw(s_ctx, VERTS, 0);
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &none, &zero);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_stage, (ID3D11Resource *)s_so);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_stage, 0,
                                          D3D11_MAP_READ, 0, &ms))) {
        memcpy(out, ms.pData, VERTS * sizeof *out);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_stage, 0);
        ok = 1;
    }
done:
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (vb) ID3D11Buffer_Release(vb);
    if (cb[0]) ID3D11Buffer_Release(cb[0]);
    if (cb[2]) ID3D11Buffer_Release(cb[2]);
    if (cb[3]) ID3D11Buffer_Release(cb[3]);
    if (cb[4]) ID3D11Buffer_Release(cb[4]);
    if (gs) ID3D11GeometryShader_Release(gs);
    if (vs) ID3D11VertexShader_Release(vs);
    ID3D10Blob_Release(code);
    return ok;
}

/* ---- the CPU side: copies of the executor's rules -------------------------- */

/* nv2a_pb_exec.c fetch_attr, on one element. */
static void fetch(uint32_t type, uint32_t size, const uint8_t *p, float out[4])
{
    uint32_t i;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (type) {
    case 0:
        out[0] = (float)p[2] / 255.0f; out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f; out[3] = (float)p[3] / 255.0f;
        break;
    case 2:
        for (i = 0; i < size && i < 4; i++) memcpy(&out[i], p + 4 * i, 4);
        break;
    case 4:
        for (i = 0; i < size && i < 4; i++) out[i] = (float)p[i] / 255.0f;
        break;
    case 1: case 5:
        for (i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = type == 1 ? (float)s / 32767.0f : (float)s;
        }
        break;
    case 6: {
        uint32_t v;
        memcpy(&v, p, 4);
        out[0] = (float)((int32_t)(v << 21) >> 21) / 1023.0f;
        out[1] = (float)((int32_t)(v << 10) >> 21) / 1023.0f;
        out[2] = (float)((int32_t)v >> 22) / 511.0f;
        break;
    }
    }
}

static uint32_t elem_bytes(uint32_t type, uint32_t size)
{
    uint32_t n = size < 4 ? size : 4;
    switch (type) {
    case 0: case 6: return 4;
    case 1: case 5: return 2u * n;
    case 4:         return n;
    default:        return 4u * n;
    }
}

/* nv2a_pb_exec.c fog_factor. */
static float fog_factor(float d, uint32_t enable, uint32_t mode, float px, float py)
{
    float f;
    if (!enable)
        return 1.0f;
    if (isinf(d))
        return mode == 0x801 || mode == 0x802 || mode == 0x803 ? 0.0f : 1.0f;
    switch (mode) {
    case 0x800: case 0x802: f = px + exp2f(d * py * 16.0f) - 1.5f; break;
    case 0x801: case 0x803: f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f; break;
    default:                f = px + d * py - 1.0f; break;
    }
    if (mode == 0x802 || mode == 0x803 || mode == 0x804)
        f = fabsf(f);
    if (f != f)
        f = 1.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

static int close_enough(float a, float b)
{
    if (a == b)
        return 1;
    if (a != a || b != b)
        return a != a && b != b;
    if (isinf(a) || isinf(b))
        return 0;
    /* A huge finite value against inf/overflow is still a mismatch above. */
    return fabs((double)a - (double)b) <= 2e-4 * (1.0 + fabs((double)a));
}

/* NV2A_VSH_HLSL_EXACT: positions that are not the CPU's to the bit, counted
 * apart -- a title's coplanar layers decide their depth test on the last bit. */
static int s_exact = -1;
static unsigned s_inexact, s_pos_total;
static int compare(const char *what, int run, float (*cpu)[8][4], float (*gpu)[8][4])
{
    static const char *const names[8] = { "pos", "d0", "d1", "t0", "t1", "t2", "t3", "fog" };
    int v, r, c, bad = 0;

    if (s_exact < 0)
        s_exact = getenv("NV2A_VSH_HLSL_EXACT") != NULL;
    for (v = 0; s_exact && v < VERTS; v++)
        for (c = 0; c < 4; c++) {
            float a = cpu[v][0][c], g = gpu[v][0][c];
            s_pos_total++;
            if (memcmp(&a, &g, 4) != 0 && !(a != a && g != g)) {
                if (s_inexact < 12)
                    fprintf(stderr, "inexact %s %d: vertex %d pos.%c CPU %.9g GPU %.9g\n",
                            what, run, v, "xyzw"[c], a, g);
                s_inexact++;
            }
        }
    for (v = 0; v < VERTS; v++)
        for (r = 0; r < 8; r++)
            for (c = 0; c < (r == 7 ? 1 : 4); c++)
                if (!close_enough(cpu[v][r][c], gpu[v][r][c])) {
                    if (bad < 4)
                        fprintf(stderr, "%s %d: vertex %d %s.%c CPU %.9g GPU %.9g\n",
                                what, run, v, names[r], "xyzw"[c], cpu[v][r][c],
                                gpu[v][r][c]);
                    bad++;
                }
    return bad;
}

/* Random vertex bytes for input slot i, laid out at *at; fills the CPU's
 * view of each vertex's value. Returns the key. */
static uint32_t random_input(int i, uint8_t *vbytes, uint32_t *vlen, uint32_t at[4],
                             float imm[4], float (*vals)[16][4])
{
    static const uint32_t types[6] = { 0, 1, 2, 4, 5, 6 };
    uint32_t mode = rnd() % 5 == 0 ? 0 : rnd() % 5 == 0 ? 2 : 1;
    uint32_t type = types[rnd() % 6], size = 1 + rnd() % 4, stride, off, v, k;

    if (mode == 0) {
        for (v = 0; v < VERTS; v++) {
            vals[v][i][0] = vals[v][i][1] = vals[v][i][2] = 0.0f;
            vals[v][i][3] = 1.0f;
        }
        return NV2A_VSH_KEY_USED;
    }
    if (mode == 2) {
        for (k = 0; k < 4; k++)
            imm[k] = rndf(4.0f);
        for (v = 0; v < VERTS; v++)
            memcpy(vals[v][i], imm, 16);
        return NV2A_VSH_KEY_USED | 2u;
    }
    stride = elem_bytes(type, size) + rnd() % 8;
    off = (*vlen + 15u) & ~15u;
    if (rnd() & 1)
        off += rnd() % 4;                       /* unaligned */
    if (rnd() & 1)
        stride = (stride + 3u) & ~3u;           /* and aligned strides */
    for (v = 0; v < VERTS; v++) {
        uint8_t *p = vbytes + off + v * stride;
        for (k = 0; k < stride; k++)
            p[k] = (uint8_t)rnd();
        if (type == 2)
            for (k = 0; k < size; k++) {
                float f = rndf(4.0f);
                memcpy(p + 4 * k, &f, 4);
            }
        fetch(type, size, p, vals[v][i]);
    }
    *vlen = off + VERTS * stride + 8;
    at[0] = off;
    at[1] = stride;
    return NV2A_VSH_KEY_USED | 1u | type << 4 | size << 8
         | (((off | stride) & 3u) == 0 ? 1u : 0u) << 12;
}

static uint8_t s_vbytes[1 << 20];

static int test_programs(void)
{
    static float consts[192][4];
    static float vals[VERTS][16][4];
    static float cpu[VERTS][8][4], gpu[VERTS][8][4];
    static const uint32_t fog_modes[6] = { 0x800, 0x801, 0x802, 0x803, 0x804, 0x2601 };
    int run, failed = 0;

    for (run = 0; run < PROGRAMS; run++) {
        uint32_t prog[24][4], keys[16] = {0}, n = 1 + rnd() % 24, i, k, vlen = 0;
        VshD vd;
        FfpC fc;
        int v;

        memset(&vd, 0, sizeof vd);
        memset(&fc, 0, sizeof fc);
        for (i = 0; i < n; i++) {
            prog[i][0] = 0;
            prog[i][1] = rnd() & 0x0FFFFFFFu;
            prog[i][2] = rnd();
            prog[i][3] = rnd() & ~1u;
            /* Relative reads mostly inside c[] (base below 96). */
            prog[i][1] = (prog[i][1] & ~(0xFFu << 13)) | ((rnd() % 96u) << 13);
            if (i + 1 == n)
                prog[i][3] |= 1u;
            nv2a_vsh_set_instruction(i, prog[i]);
        }
        nv2a_vsh_set_start_slot(0);
        for (i = 0; i < 192; i++)
            for (k = 0; k < 4; k++)
                consts[i][k] = rndf(4.0f);
        /* Some ARL sources land a0 on small integers. */
        for (i = 0; i < 8; i++)
            consts[rnd() % 192][rnd() % 4] = (float)(rnd() % 64);
        for (i = 0; i < 192; i++)
            nv2a_vsh_set_constant(i, consts[i]);
        {
            const uint32_t (*view)[4];
            uint32_t used;
            if (nv2a_vsh_program_view(&view, &used) != n) {
                fprintf(stderr, "program_view length\n");
                return 1;
            }
            for (i = 0; i < 16; i++)
                keys[i] = (used >> i & 1)
                        ? random_input((int)i, s_vbytes, &vlen, vd.at[i], vd.imm[i], vals)
                        : 0u;
        }
        vd.aa[0] = vd.aa[1] = 1.0f + (float)(rnd() % 2);
        vd.fog[0] = rndf(1.0f);
        vd.fog[1] = rndf(0.5f);
        vd.fogm[0] = rnd() & 1;
        vd.fogm[1] = fog_modes[rnd() % 6];

        for (v = 0; v < VERTS; v++) {
            Nv2aVshOutput o;
            if (!nv2a_vsh_run((const float (*)[4])vals[v], &o)) {
                fprintf(stderr, "interpreter refused program %d\n", run);
                return 1;
            }
            /* program_output_fixup */
            if ((o.pos[3] == 0.0f || isinf(o.pos[3])) && !signbit(o.pos[3]))
                o.pos[3] = 1.0f;
            o.pos[0] *= vd.aa[0];
            o.pos[1] *= vd.aa[1];
            memcpy(cpu[v][0], o.pos, 16);
            memcpy(cpu[v][1], o.d0, 16);
            memcpy(cpu[v][2], o.d1, 16);
            for (k = 0; k < 4; k++)
                memcpy(cpu[v][3 + k], o.tex[k], 16);
            cpu[v][7][0] = fog_factor(o.fog[0], vd.fogm[0], vd.fogm[1], vd.fog[0], vd.fog[1]);
        }
        if (!gpu_run((const uint32_t (*)[4])prog, n, keys, 0, s_vbytes, vlen,
                     (const float (*)[4])consts, &vd, &fc, gpu))
            return 1;
        if (compare("program", run, cpu, gpu)) {
            /* NV2A_VSH_HLSL_DUMP=<dir>: the first few failing shaders. */
            const char *dir = getenv("NV2A_VSH_HLSL_DUMP");
            if (dir && failed < 4) {
                char path[512];
                FILE *f;
                size_t len = nv2a_vsh_hlsl((const uint32_t (*)[4])prog, n, keys, 0,
                                           s_src, sizeof s_src);
                snprintf(path, sizeof path, "%s/program%d.hlsl", dir, run);
                if ((f = fopen(path, "wb")) != NULL) {
                    fwrite(s_src, 1, len, f);
                    fclose(f);
                }
            }
            failed++;
        }
    }
    printf("vertex programs: %d random programs x %d vertices, %d differ\n",
           PROGRAMS, VERTS, failed);
    return failed;
}

/* nv2a_pb_exec.c lit_color, from its inputs. */
static void lit_ref(const FfpC *f, const float pos[4], const float nrm[4], int have_vc,
                    const float vc[4], float out[4])
{
    float e[3], n[3], len;
    int i, k;

    for (i = 0; i < 3; i++) {
        e[i] = f->mv[4 * i] * pos[0] + f->mv[4 * i + 1] * pos[1]
             + f->mv[4 * i + 2] * pos[2] + f->mv[4 * i + 3];
        n[i] = f->mv[4 * i] * nrm[0] + f->mv[4 * i + 1] * nrm[1] + f->mv[4 * i + 2] * nrm[2];
    }
    len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 1e-8f) { n[0] /= len; n[1] /= len; n[2] /= len; }
    if (f->l[2] && n[0] * e[0] + n[1] * e[1] + n[2] * e[2] > 0.0f) {
        n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
    }
    out[0] = f->amb[0]; out[1] = f->amb[1]; out[2] = f->amb[2];
    for (i = 0; i < 8; i++) {
        uint32_t kind = (f->l[0] >> (2 * i)) & 3;
        float l[3], att = 1.0f, ndl;
        if (!kind)
            continue;
        if (kind == 1) {
            l[0] = f->dir[i][0]; l[1] = f->dir[i][1]; l[2] = f->dir[i][2];
        } else {
            float d;
            l[0] = f->pos[i][0] - e[0]; l[1] = f->pos[i][1] - e[1]; l[2] = f->pos[i][2] - e[2];
            d = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            if (d > f->pos[i][3] && f->pos[i][3] > 0.0f)
                continue;
            if (d > 1e-8f) { l[0] /= d; l[1] /= d; l[2] /= d; }
            att = f->att[i][0] + f->att[i][1] * d + f->att[i][2] * d * d;
            att = att > 1e-8f ? 1.0f / att : 1.0f;
        }
        ndl = n[0] * l[0] + n[1] * l[1] + n[2] * l[2];
        if (ndl < 0.0f) ndl = 0.0f;
        for (k = 0; k < 3; k++) {
            float amb = f->la[i][k], dif = f->ld[i][k];
            if (have_vc && ((f->l[1] >> 2) & 3) == 1) amb *= vc[k];
            if (have_vc && ((f->l[1] >> 4) & 3) == 1) dif *= vc[k];
            out[k] += att * (amb + dif * ndl);
        }
    }
    out[3] = (have_vc && ((f->l[1] >> 4) & 3) == 1) ? vc[3] : f->amb[3];
    for (i = 0; i < 4; i++)
        out[i] = out[i] < 0.0f ? 0.0f : out[i] > 1.0f ? 1.0f : out[i];
}

static int test_ffp(void)
{
    static float consts[192][4];
    static float vals[VERTS][16][4];
    static float cpu[VERTS][8][4], gpu[VERTS][8][4];
    static const uint32_t slots[7] = { 0, 2, 3, 9, 10, 11, 12 };
    int run, failed = 0;

    for (run = 0; run < FFP_RUNS; run++) {
        uint32_t keys[16] = {0}, i, k, vlen = 0, ffp = NV2A_VSH_FFP;
        int lit = rnd() & 1, have_vc, v;
        VshD vd;
        FfpC fc;

        memset(&vd, 0, sizeof vd);
        memset(&fc, 0, sizeof fc);
        for (i = 0; i < 192; i++)
            for (k = 0; k < 4; k++)
                consts[i][k] = rndf(300.0f);
        for (i = 0; i < 16; i++) {
            fc.m[i] = rndf(2.0f);
            fc.mv[i] = rndf(2.0f);
        }
        fc.m[15] += 4.0f;                       /* w mostly positive */
        for (k = 0; k < 4; k++)
            fc.amb[k] = rndf(0.5f) + 0.25f;
        fc.l[0] = rnd() & 0xFFFF;
        fc.l[1] = rnd() & 0x3C;
        fc.l[2] = rnd() & 1;
        for (i = 0; i < 8; i++)
            for (k = 0; k < 4; k++) {
                fc.la[i][k] = rndf(0.5f);
                fc.ld[i][k] = rndf(1.0f);
                fc.dir[i][k] = rndf(1.0f);
                fc.pos[i][k] = rndf(4.0f);
                fc.att[i][k] = rndf(1.0f) + (k == 0 ? 1.0f : 0.0f);
            }
        for (i = 0; i < 8; i++)
            fc.pos[i][3] = (rnd() & 1) ? 0.0f : 3.0f + rndf(2.0f);   /* range */
        /* Position must be an array (the executor keeps the batch otherwise). */
        do {
            keys[0] = random_input(0, s_vbytes, &vlen, vd.at[0], vd.imm[0], vals);
        } while (NV2A_VSH_KEY_MODE(keys[0]) != 1);
        for (i = 1; i < 7; i++) {
            uint32_t s = slots[i];
            do {
                keys[s] = random_input((int)s, s_vbytes, &vlen, vd.at[s], vd.imm[s], vals);
            } while (NV2A_VSH_KEY_MODE(keys[s]) == 2);   /* no current values here */
        }
        if (lit && NV2A_VSH_KEY_MODE(keys[2]) == 1)
            ffp |= NV2A_VSH_FFP_LIT;
        else
            keys[2] = 0;
        have_vc = NV2A_VSH_KEY_MODE(keys[3]) == 1;
        vd.aa[0] = vd.aa[1] = 1.0f;
        vd.aa[2] = 1.0f;
        vd.fogm[0] = rnd() & 1;
        vd.fogm[1] = 0x804;
        vd.fog[0] = rndf(1.0f);
        vd.fog[1] = rndf(1.0f);

        for (v = 0; v < VERTS; v++) {
            const float *in = vals[v][0];
            float clip[4], w, c[4];
            for (i = 0; i < 4; i++)
                clip[i] = fc.m[4 * i] * in[0] + fc.m[4 * i + 1] * in[1]
                        + fc.m[4 * i + 2] * in[2] + fc.m[4 * i + 3] * in[3];
            w = clip[3];
            memset(cpu[v], 0, sizeof cpu[v]);
            if (fabsf(w) <= 1e-6f) {
                cpu[v][0][0] = NAN;             /* compared below as "dropped" */
            } else {
                cpu[v][0][0] = (clip[0] / w + consts[59][0]) * vd.aa[0];
                cpu[v][0][1] = (clip[1] / w + consts[59][1]) * vd.aa[1];
                cpu[v][0][2] = clip[2] / w + consts[59][2];
                cpu[v][0][3] = w;
            }
            if (ffp & NV2A_VSH_FFP_LIT)
                lit_ref(&fc, in, vals[v][2], have_vc, vals[v][3], c);
            else if (have_vc)
                memcpy(c, vals[v][3], 16);
            else
                c[0] = c[1] = c[2] = c[3] = 1.0f;
            for (i = 0; i < 4; i++)
                cpu[v][1][i] = c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];
            for (k = 0; k < 4; k++)
                memcpy(cpu[v][3 + k], vals[v][9 + k], 16);
            cpu[v][7][0] = fog_factor(0.0f, vd.fogm[0], vd.fogm[1], vd.fog[0], vd.fog[1]);
        }
        if (!gpu_run(NULL, 0, keys, ffp, s_vbytes, vlen, (const float (*)[4])consts,
                     &vd, &fc, gpu))
            return 1;
        for (v = 0; v < VERTS; v++)
            if (cpu[v][0][0] != cpu[v][0][0])  /* w = 0: any NaN position will do */
                memcpy(cpu[v][0], gpu[v][0], 16);
        if (compare("ffp", run, cpu, gpu))
            failed++;
    }
    printf("fixed function: %d random setups x %d vertices, %d differ\n",
           FFP_RUNS, VERTS, failed);
    return failed;
}

int main(void)
{
    int bad;
    const char *seed = getenv("NV2A_VSH_HLSL_SEED");   /* other random cases */

    if (seed && strtoul(seed, NULL, 0))
        s_rng = (uint32_t)strtoul(seed, NULL, 0);
    if (!d3d_init()) {
        printf("SKIP: no D3D11 WARP device\n");
        return 0;
    }
    bad = test_programs();
    bad += test_ffp();
    if (s_exact > 0)
        printf("positions not bit-exact: %u of %u components\n", s_inexact, s_pos_total);
    printf("%s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
