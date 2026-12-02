/* Register combiner programs as D3D writes them, checked against the result
 * the hardware would give. */
#include "nv2a_combiner.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define NEAR(a, b) (fabsf((a) - (b)) < 1e-4f)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)

enum { ZERO = 0, C0 = 1, V0 = 4, V1 = 5, T0 = 8, T1 = 9, R0 = 12, SUM = 14 };
#define ALPHA 0x10
#define INVERT 0x20        /* unsigned invert: 1 - x */
#define EXPAND 0x40        /* 2x - 1 */
/* The interpreter nv2a_rc_eval's decoded form replaced (nv2a_combiner.c). */
void nv2a_rc_eval_reference(const Nv2aCombiner *rc, const float v0[4],
                            const float v1[4], const float fog[4],
                            const float t[4][4], float out[4]);

static uint32_t s_rng = 0x12345678u;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
static float rndf(void) { return (float)(rnd() & 0xFFFF) / 32768.0f - 0.5f; }

#define ICW(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

int main(void)
{
    Nv2aCombiner rc;
    float v0[4] = {0.5f, 1.0f, 0.25f, 0.5f}, v1[4] = {0};
    float fog[4] = {0, 0, 0, 1}, t[4][4] = {{0}}, out[4];

    /* D3D MODULATE, one stage: r0 = t0 * v0 (AB into sum via +0), final
     * passes r0 through as D with alpha from r0. */
    memset(&rc, 0, sizeof rc);
    rc.control = 1;
    rc.stage_program = 1;                        /* stage 0: 2D texture */
    rc.color_icw[0] = ICW(T0, V0, ZERO, ZERO);
    rc.alpha_icw[0] = ICW(T0 | ALPHA, V0 | ALPHA, ZERO, ZERO);
    rc.color_ocw[0] = R0 << 8;                   /* sum -> r0 */
    rc.alpha_ocw[0] = R0 << 8;
    rc.final0 = ICW(ZERO, ZERO, ZERO, R0);
    rc.final1 = ICW(ZERO, ZERO, R0 | ALPHA, 0);
    t[0][0] = 0.5f; t[0][1] = 0.5f; t[0][2] = 1.0f; t[0][3] = 1.0f;
    nv2a_rc_eval(&rc, v0, v1, fog, t, out);
    CHECK(NEAR(out[0], 0.25f) && NEAR(out[1], 0.5f) && NEAR(out[2], 0.25f));
    CHECK(NEAR(out[3], 0.5f));

    /* A scene-plus-glow composite: final = lerp(t1, t0, c0.a) with the
     * factor from SPECULAR_FOG_FACTOR, which is c0 in the final stage. */
    memset(&rc, 0, sizeof rc);
    rc.control = 0;
    rc.final0 = ICW(C0 | ALPHA, T0, T1, ZERO);
    rc.final1 = ICW(ZERO, ZERO, ZERO | INVERT, 0);   /* alpha = 1 */
    rc.final_c0 = 0x40000000u;                        /* a = 64/255 */
    t[0][0] = 1.0f; t[1][0] = 0.0f;
    nv2a_rc_eval(&rc, v0, v1, fog, t, out);
    CHECK(NEAR(out[0], 64.0f / 255.0f) && NEAR(out[3], 1.0f));

    /* Expand-normal dot product (bump lighting): dot(2t0-1, 2v0-1) into r0. */
    memset(&rc, 0, sizeof rc);
    rc.control = 1;
    rc.color_icw[0] = ICW(T0 | EXPAND, V0 | EXPAND, ZERO, ZERO);
    rc.color_ocw[0] = (R0 << 4) | (2u << 12);          /* AB dot -> r0 */
    t[0][0] = 1.0f; t[0][1] = 0.5f; t[0][2] = 0.5f;    /* (1,0,0) */
    v0[0] = 1.0f; v0[1] = 0.5f; v0[2] = 0.5f;          /* (1,0,0) */
    nv2a_rc_eval(&rc, v0, v1, fog, t, out);            /* no final: r0 */
    CHECK(NEAR(out[0], 1.0f) && NEAR(out[1], 1.0f) && NEAR(out[2], 1.0f));

    /* The decoded program against the interpreter, on random programs and
     * inputs: every register word random, so every input mapping, output
     * scale, mux, dot product and final-combiner flag is exercised. Values
     * run a little outside [0,1] so the mappings' clamps matter. */
    {
        int prog, px, i, j;
        for (prog = 0; prog < 2000; prog++) {
            uint32_t *w = (uint32_t *)&rc;
            for (i = 0; i < (int)(sizeof rc / 4); i++)
                w[i] = rnd();
            rc.control = (rc.control & ~0xFFu) | (rnd() % 10);
            if (prog & 1) { rc.final0 = 0; rc.final1 = 0; }
            for (px = 0; px < 8; px++) {
                float ref[4];
                for (i = 0; i < 4; i++) {
                    v0[i] = rndf() + 0.5f; v1[i] = rndf() + 0.5f;
                    fog[i] = rndf() + 0.5f;
                    for (j = 0; j < 4; j++) t[j][i] = rndf() + 0.5f;
                }
                nv2a_rc_eval(&rc, v0, v1, fog, t, out);
                nv2a_rc_eval_reference(&rc, v0, v1, fog, t, ref);
                for (i = 0; i < 4; i++)
                    if (!NEAR(out[i], ref[i])) {
                        printf("FAIL program %d pixel %d channel %d: %f vs %f\n",
                               prog, px, i, out[i], ref[i]);
                        return 1;
                    }
            }
        }
    }

    puts("ok");
    return 0;
}
