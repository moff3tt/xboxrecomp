/**
 * NV2A register combiners. See nv2a_combiner.h.
 *
 * Register numbers (an input or output byte's low nibble):
 *   0 zero/discard  1 c0  2 c1  3 fog  4 v0  5 v1  8-11 t0-t3  12 r0  13 r1
 *   14 v1+r0 sum and 15 E*F product (final combiner only)
 * An input byte is reg | alpha<<4 | mapping<<5. In the RGB portion the alpha
 * bit replicates .a; in the alpha portion it picks .a over .b.
 */
#include "nv2a_combiner.h"

#include <string.h>

/* The rasteriser evaluates pixels on several threads. */
#if defined(_MSC_VER)
#define NV_RC_TLS __declspec(thread)
#else
#define NV_RC_TLS __thread
#endif

enum { R_ZERO = 0, R_C0 = 1, R_C1 = 2, R_FOG = 3, R_V0 = 4, R_V1 = 5,
       R_T0 = 8, R_R0 = 12, R_R1 = 13, R_SUM = 14, R_EF = 15 };

void nv2a_rc_unpack(uint32_t c, float o[4])
{
    o[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((c >>  8) & 0xFF) / 255.0f;
    o[2] = (float)( c        & 0xFF) / 255.0f;
    o[3] = (float)( c >> 24        ) / 255.0f;
}

/* D3DCOLOR to floats, memoised: a program's constants are the same for
 * every pixel of a batch, and unpacking them per pixel was a measurable
 * share of the executor. */
static const float *unpack_cached(uint32_t c)
{
    static NV_RC_TLS uint32_t key[16];
    static NV_RC_TLS float val[16][4];
    static NV_RC_TLS int valid[16];
    unsigned slot = (c ^ (c >> 8) ^ (c >> 16) ^ (c >> 24)) & 15u;
    if (!valid[slot] || key[slot] != c) {
        nv2a_rc_unpack(c, val[slot]);
        key[slot] = c;
        valid[slot] = 1;
    }
    return val[slot];
}

static float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

/* PS_INPUTMAPPING, psh.c get_input_var. */
static float map_in(float x, uint32_t byte)
{
    float p = x < 0.0f ? 0.0f : x;
    switch ((byte >> 5) & 7) {
    case 0:  return p;                               /* unsigned identity */
    case 1:  return 1.0f - clampf(x, 0.0f, 1.0f);    /* unsigned invert   */
    case 2:  return 2.0f * p - 1.0f;                 /* expand normal     */
    case 3:  return -2.0f * p + 1.0f;                /* expand negate     */
    case 4:  return p - 0.5f;                        /* half-bias normal  */
    case 5:  return -p + 0.5f;                       /* half-bias negate  */
    case 6:  return x;                               /* signed identity   */
    default: return -x;                              /* signed negate     */
    }
}

/* PS_COMBINEROUTPUT scale/bias, psh.c get_output. */
static float map_out(float x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: return x - 0.5f;
    case 0x10: return x * 2.0f;
    case 0x18: return (x - 0.5f) * 2.0f;
    case 0x20: return x * 4.0f;
    case 0x30: return x * 0.5f;
    default:   return x;
    }
}

static void read_rgb(float R[16][4], uint32_t byte, float v[3])
{
    const float *r = R[byte & 0xF];
    int i;
    for (i = 0; i < 3; i++)
        v[i] = map_in((byte & 0x10) ? r[3] : r[i], byte);
}

static float read_alpha(float R[16][4], uint32_t byte)
{
    const float *r = R[byte & 0xF];
    return map_in((byte & 0x10) ? r[3] : r[2], byte);
}

/* ── The program, decoded once ──────────────────────────────────────────
 *
 * nv2a_rc_eval runs for every pixel the rasteriser writes, and the program
 * only changes between batches. Decoding it per pixel -- unpacking both
 * constants of every stage through a hash, and a switch per input channel --
 * was most of the software rasteriser's time: JSRF's logo screens, one
 * full-screen pass a frame, ran at 4 fps on one thread. The decoded form
 * below is cached per thread and rebuilt when the register words change.
 * The arithmetic is the interpreter's, operation for operation. */

/* An input mapping as `s * f(x) + b`, f being max(x, 0), clamp(x, 0, 1) or
 * x itself (map_in). */
enum { IN_POS = 0, IN_SAT = 1, IN_RAW = 2 };
typedef struct {
    uint8_t reg, alpha, mode, pad;   /* alpha: read .a (rgb) / .a over .b */
    float s, b;
} RcIn;

typedef struct {
    RcIn in[4], ain[4];
    float c0[4], c1[4];
    uint32_t fl, afl;
    uint8_t out_ab, out_cd, out_sum;         /* rgb destinations */
    uint8_t aout_ab, aout_cd, aout_sum;      /* alpha destinations */
} RcStage;

typedef struct {
    Nv2aCombiner key;
    int valid;
    uint32_t n, flags;
    int r0a_from_t0, has_final;
    RcStage st[8];
    RcIn fin[6], fin_g;                      /* A B C D E F, G */
    float fc0[4], fc1[4];
    uint32_t fflags;
} RcProg;

static RcIn decode_in(uint32_t byte)
{
    static const struct { uint8_t mode; float s, b; } M[8] = {
        { IN_POS,  1.0f,  0.0f },   /* unsigned identity */
        { IN_SAT, -1.0f,  1.0f },   /* unsigned invert   */
        { IN_POS,  2.0f, -1.0f },   /* expand normal     */
        { IN_POS, -2.0f,  1.0f },   /* expand negate     */
        { IN_POS,  1.0f, -0.5f },   /* half-bias normal  */
        { IN_POS, -1.0f,  0.5f },   /* half-bias negate  */
        { IN_RAW,  1.0f,  0.0f },   /* signed identity   */
        { IN_RAW, -1.0f,  0.0f },   /* signed negate     */
    };
    RcIn r;
    uint32_t m = (byte >> 5) & 7;
    r.reg = (uint8_t)(byte & 0xF);
    r.alpha = (uint8_t)((byte >> 4) & 1);
    r.mode = M[m].mode;
    r.pad = 0;
    r.s = M[m].s;
    r.b = M[m].b;
    return r;
}

static void compile(RcProg *p, const Nv2aCombiner *rc)
{
    uint32_t s;
    int k;

    p->key = *rc;
    p->valid = 1;
    p->n = rc->control & 0xFF;
    if (p->n > 8)
        p->n = 8;
    p->flags = rc->control >> 8;
    p->r0a_from_t0 = (rc->stage_program & 0x1F) != 0;
    for (s = 0; s < p->n; s++) {
        RcStage *st = &p->st[s];
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        for (k = 0; k < 4; k++) {
            st->in[k] = decode_in(icw >> (24 - 8 * k));
            st->ain[k] = decode_in(aicw >> (24 - 8 * k));
        }
        nv2a_rc_unpack(rc->factor0[(p->flags & 0x010) ? s : 0], st->c0);
        nv2a_rc_unpack(rc->factor1[(p->flags & 0x100) ? s : 0], st->c1);
        st->fl = ocw >> 12;
        st->afl = aocw >> 12;
        st->out_ab = (uint8_t)((ocw >> 4) & 0xF);
        st->out_cd = (uint8_t)(ocw & 0xF);
        st->out_sum = (uint8_t)((ocw >> 8) & 0xF);
        st->aout_ab = (uint8_t)((aocw >> 4) & 0xF);
        st->aout_cd = (uint8_t)(aocw & 0xF);
        st->aout_sum = (uint8_t)((aocw >> 8) & 0xF);
    }
    p->has_final = rc->final0 || rc->final1;
    if (p->has_final) {
        for (k = 0; k < 4; k++)
            p->fin[k] = decode_in(rc->final0 >> (24 - 8 * k));
        p->fin[4] = decode_in(rc->final1 >> 24);
        p->fin[5] = decode_in(rc->final1 >> 16);
        p->fin_g = decode_in(rc->final1 >> 8);
        p->fflags = rc->final1 & 0xFF;
        nv2a_rc_unpack(rc->final_c0, p->fc0);
        nv2a_rc_unpack(rc->final_c1, p->fc1);
    }
}

static float apply_in(const RcIn *in, float x)
{
    if (in->mode == IN_POS)
        x = x < 0.0f ? 0.0f : x;
    else if (in->mode == IN_SAT)
        x = clampf(x, 0.0f, 1.0f);
    return in->s * x + in->b;
}

static void fetch_rgb(float R[16][4], const RcIn *in, float v[3])
{
    const float *r = R[in->reg];
    if (in->alpha) {
        v[0] = v[1] = v[2] = apply_in(in, r[3]);
    } else {
        v[0] = apply_in(in, r[0]);
        v[1] = apply_in(in, r[1]);
        v[2] = apply_in(in, r[2]);
    }
}

static float fetch_alpha(float R[16][4], const RcIn *in)
{
    return apply_in(in, R[in->reg][in->alpha ? 3 : 2]);
}

static const RcProg *program_for(const Nv2aCombiner *rc)
{
    static NV_RC_TLS RcProg prog;
    if (!prog.valid || memcmp(&prog.key, rc, sizeof *rc) != 0)
        compile(&prog, rc);
    return &prog;
}

void nv2a_rc_eval(const Nv2aCombiner *rc, const float v0[4],
                  const float v1[4], const float fog[4],
                  const float t[4][4], float out[4])
{
    const RcProg *p = program_for(rc);
    float R[16][4];
    uint32_t s;
    int i;

    for (i = 0; i < 4; i++) {
        R[0][i] = R[6][i] = R[7][i] = 0.0f;
        R[12][i] = R[13][i] = R[14][i] = R[15][i] = 0.0f;
        R[R_FOG][i] = fog[i];
        R[R_V0][i] = v0[i];
        R[R_V1][i] = v1[i];
        R[R_T0 + 0][i] = t[0][i];
        R[R_T0 + 1][i] = t[1][i];
        R[R_T0 + 2][i] = t[2][i];
        R[R_T0 + 3][i] = t[3][i];
    }
    R[R_R0][3] = p->r0a_from_t0 ? t[0][3] : 1.0f;

    for (s = 0; s < p->n; s++) {
        const RcStage *st = &p->st[s];
        uint32_t fl = st->fl, afl = st->afl;
        float A[3], B[3], C[3], D[3], ab[3], cd[3], ms[3];
        float aA, aB, aC, aD, aab, acd, ams;
        int mux_cd;

        memcpy(R[R_C0], st->c0, 16);
        memcpy(R[R_C1], st->c1, 16);
        mux_cd = (p->flags & 1) ? R[R_R0][3] >= 0.5f
                                : ((int)(R[R_R0][3] * 255.0f) & 1);
        fetch_rgb(R, &st->in[0], A); fetch_rgb(R, &st->in[1], B);
        fetch_rgb(R, &st->in[2], C); fetch_rgb(R, &st->in[3], D);
        aA = fetch_alpha(R, &st->ain[0]); aB = fetch_alpha(R, &st->ain[1]);
        aC = fetch_alpha(R, &st->ain[2]); aD = fetch_alpha(R, &st->ain[3]);

        {
            float dab = A[0] * B[0] + A[1] * B[1] + A[2] * B[2];
            float dcd = C[0] * D[0] + C[1] * D[1] + C[2] * D[2];
            for (i = 0; i < 3; i++) {
                float pab = (fl & 2) ? dab : A[i] * B[i];
                float pcd = (fl & 1) ? dcd : C[i] * D[i];
                float sum = (fl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
                ab[i] = clampf(map_out(pab, fl & 0x38), -1.0f, 1.0f);
                cd[i] = clampf(map_out(pcd, fl & 0x38), -1.0f, 1.0f);
                ms[i] = clampf(map_out(sum, fl & 0x38), -1.0f, 1.0f);
            }
        }
        {
            float pab = aA * aB, pcd = aC * aD;
            float sum = (afl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
            aab = clampf(map_out(pab, afl & 0x38), -1.0f, 1.0f);
            acd = clampf(map_out(pcd, afl & 0x38), -1.0f, 1.0f);
            ams = clampf(map_out(sum, afl & 0x38), -1.0f, 1.0f);
        }
        if (st->out_ab) {
            float *d = R[st->out_ab];
            d[0] = ab[0]; d[1] = ab[1]; d[2] = ab[2];
            if (fl & 0x80) d[3] = ab[2];
        }
        if (st->out_cd) {
            float *d = R[st->out_cd];
            d[0] = cd[0]; d[1] = cd[1]; d[2] = cd[2];
            if (fl & 0x40) d[3] = cd[2];
        }
        if (st->out_sum) {
            float *d = R[st->out_sum];
            d[0] = ms[0]; d[1] = ms[1]; d[2] = ms[2];
        }
        if (st->aout_ab)  R[st->aout_ab][3] = aab;
        if (st->aout_cd)  R[st->aout_cd][3] = acd;
        if (st->aout_sum) R[st->aout_sum][3] = ams;
        R[R_ZERO][0] = R[R_ZERO][1] = R[R_ZERO][2] = R[R_ZERO][3] = 0.0f;
    }

    if (p->has_final) {
        uint32_t fflags = p->fflags;
        float A[3], B[3], C[3], D[3], E[3], F[3];

        memcpy(R[R_C0], p->fc0, 16);
        memcpy(R[R_C1], p->fc1, 16);
        for (i = 0; i < 3; i++) {
            float a = (fflags & 0x40) ? 1.0f - R[R_V1][i] : R[R_V1][i];
            float b = (fflags & 0x20) ? 1.0f - R[R_R0][i] : R[R_R0][i];
            R[R_SUM][i] = (fflags & 0x80) ? clampf(a + b, 0.0f, 1.0f) : a + b;
        }
        R[R_SUM][3] = 0.0f;
        fetch_rgb(R, &p->fin[4], E);
        fetch_rgb(R, &p->fin[5], F);
        for (i = 0; i < 3; i++)
            R[R_EF][i] = E[i] * F[i];
        R[R_EF][3] = 0.0f;
        fetch_rgb(R, &p->fin[0], A); fetch_rgb(R, &p->fin[1], B);
        fetch_rgb(R, &p->fin[2], C); fetch_rgb(R, &p->fin[3], D);
        for (i = 0; i < 3; i++)
            out[i] = D[i] + C[i] * (1.0f - A[i]) + B[i] * A[i];
        out[3] = fetch_alpha(R, &p->fin_g);
    } else {
        for (i = 0; i < 4; i++)
            out[i] = R[R_R0][i];
    }
    for (i = 0; i < 4; i++)
        out[i] = clampf(out[i], 0.0f, 1.0f);
}

/* The interpreter the decoded form replaced, kept as the reference that
 * tests/nv2a_combiner checks it against. */
void nv2a_rc_eval_reference(const Nv2aCombiner *rc, const float v0[4],
                            const float v1[4], const float fog[4],
                            const float t[4][4], float out[4])
{
    float R[16][4];
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
    int i;

    if (n > 8)
        n = 8;
    /* Only the registers a program can read before writing need a value:
     * zero, r0, r1 and the final-combiner specials. */
    for (i = 0; i < 4; i++) {
        R[0][i] = R[6][i] = R[7][i] = 0.0f;
        R[12][i] = R[13][i] = R[14][i] = R[15][i] = 0.0f;
    }
    for (i = 0; i < 4; i++) {
        R[R_FOG][i] = fog[i];
        R[R_V0][i] = v0[i];
        R[R_V1][i] = v1[i];
        R[R_T0 + 0][i] = t[0][i];
        R[R_T0 + 1][i] = t[1][i];
        R[R_T0 + 2][i] = t[2][i];
        R[R_T0 + 3][i] = t[3][i];
    }
    /* r0.a starts as texture 0's alpha, or 1 with stage 0 off (psh.c). */
    R[R_R0][3] = (rc->stage_program & 0x1F) ? t[0][3] : 1.0f;

    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        float A[3], B[3], C[3], D[3], ab[3], cd[3], ms[3];
        float aA, aB, aC, aD, aab, acd, ams;
        int mux_cd;

        /* One c0/c1 for every stage, or one per stage (COMBINERCOUNT). */
        memcpy(R[R_C0], unpack_cached(rc->factor0[(flags & 0x010) ? s : 0]), 16);
        memcpy(R[R_C1], unpack_cached(rc->factor1[(flags & 0x100) ? s : 0]), 16);
        mux_cd = (flags & 1) ? R[R_R0][3] >= 0.5f
                             : ((int)(R[R_R0][3] * 255.0f) & 1);

        /* Both portions read before either writes (psh.c emits all the
         * arithmetic, then the assignments). */
        read_rgb(R, icw >> 24, A); read_rgb(R, icw >> 16, B);
        read_rgb(R, icw >> 8, C);  read_rgb(R, icw, D);
        aA = read_alpha(R, aicw >> 24); aB = read_alpha(R, aicw >> 16);
        aC = read_alpha(R, aicw >> 8);  aD = read_alpha(R, aicw);

        for (i = 0; i < 3; i++) {
            float dab = A[0] * B[0] + A[1] * B[1] + A[2] * B[2];
            float dcd = C[0] * D[0] + C[1] * D[1] + C[2] * D[2];
            float pab = (fl & 2) ? dab : A[i] * B[i];
            float pcd = (fl & 1) ? dcd : C[i] * D[i];
            float sum = (fl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
            ab[i] = clampf(map_out(pab, fl & 0x38), -1.0f, 1.0f);
            cd[i] = clampf(map_out(pcd, fl & 0x38), -1.0f, 1.0f);
            ms[i] = clampf(map_out(sum, fl & 0x38), -1.0f, 1.0f);
        }
        {
            float pab = aA * aB, pcd = aC * aD;
            float sum = (afl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
            aab = clampf(map_out(pab, afl & 0x38), -1.0f, 1.0f);
            acd = clampf(map_out(pcd, afl & 0x38), -1.0f, 1.0f);
            ams = clampf(map_out(sum, afl & 0x38), -1.0f, 1.0f);
        }

        /* RGB destinations; blue-to-alpha also writes the destination's .a. */
        if ((ocw >> 4) & 0xF) {
            float *d = R[(ocw >> 4) & 0xF];
            d[0] = ab[0]; d[1] = ab[1]; d[2] = ab[2];
            if (fl & 0x80) d[3] = ab[2];
        }
        if (ocw & 0xF) {
            float *d = R[ocw & 0xF];
            d[0] = cd[0]; d[1] = cd[1]; d[2] = cd[2];
            if (fl & 0x40) d[3] = cd[2];
        }
        if ((ocw >> 8) & 0xF) {
            float *d = R[(ocw >> 8) & 0xF];
            d[0] = ms[0]; d[1] = ms[1]; d[2] = ms[2];
        }
        if ((aocw >> 4) & 0xF) R[(aocw >> 4) & 0xF][3] = aab;
        if (aocw & 0xF)        R[aocw & 0xF][3] = acd;
        if ((aocw >> 8) & 0xF) R[(aocw >> 8) & 0xF][3] = ams;
        /* Register 0 is zero whatever was "written" to it. */
        R[R_ZERO][0] = R[R_ZERO][1] = R[R_ZERO][2] = R[R_ZERO][3] = 0.0f;
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, fflags = f1 & 0xFF;
        float A[3], B[3], C[3], D[3], E[3], F[3];

        memcpy(R[R_C0], unpack_cached(rc->final_c0), 16);
        memcpy(R[R_C1], unpack_cached(rc->final_c1), 16);
        /* V1R0 sum: optional complements (0x40 v1, 0x20 r0), clamp (0x80). */
        for (i = 0; i < 3; i++) {
            float a = (fflags & 0x40) ? 1.0f - R[R_V1][i] : R[R_V1][i];
            float b = (fflags & 0x20) ? 1.0f - R[R_R0][i] : R[R_R0][i];
            R[R_SUM][i] = (fflags & 0x80) ? clampf(a + b, 0.0f, 1.0f) : a + b;
        }
        R[R_SUM][3] = 0.0f;
        read_rgb(R, f1 >> 24, E);
        read_rgb(R, f1 >> 16, F);
        for (i = 0; i < 3; i++)
            R[R_EF][i] = E[i] * F[i];
        R[R_EF][3] = 0.0f;
        read_rgb(R, f0 >> 24, A); read_rgb(R, f0 >> 16, B);
        read_rgb(R, f0 >> 8, C);  read_rgb(R, f0, D);
        /* D + mix(C, B, A), alpha from G. */
        for (i = 0; i < 3; i++)
            out[i] = D[i] + C[i] * (1.0f - A[i]) + B[i] * A[i];
        out[3] = read_alpha(R, f1 >> 8);
    } else {
        for (i = 0; i < 4; i++)
            out[i] = R[R_R0][i];
    }
    for (i = 0; i < 4; i++)
        out[i] = clampf(out[i], 0.0f, 1.0f);
}
