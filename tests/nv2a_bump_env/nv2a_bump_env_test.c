/* Bump environment map stages reach the back end with their matrix.
 *
 * Stage programs BUMPENVMAP (6) and BUMPENVMAP_LUMINANCE (7) offset a
 * stage's coordinates by its 2x2 matrix (SET_TEXTURE_SET_BUMP_ENV_MAT, four
 * floats per stage) times the previous stage's texel, and mode 7 scales the
 * colour by SET_TEXTURE_SET_BUMP_ENV_SCALE * L + _OFFSET. A back end can only
 * draw them if the executor passes those six values on with the stage.
 *
 * JSRF's boost blur draws its blurred scene through a mode-6 stage under a
 * layer that fades out while boosting; without the matrix the stage read
 * zero and the screen faded toward black.
 *
 * A capture back end records the combiner batch; the test checks that each
 * stage carries its own bump values (the registers repeat every 0x40). The
 * executor first read them at 0x1B38-0x1B4C, past the end of a stage's
 * block: the matrix came out as (SCALE, OFFSET, 0, 0). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
void nv2a_gpu_progress_bump(void) {}

/* ---- capture back end --------------------------------------------------- */
static int s_draws, s_combined;
static int s_has_stage[4];
static Nv2aTexture s_stage[4];

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    (void)s; (void)rs; (void)flags; (void)argb; (void)zstencil;
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    int st;
    (void)s;
    s_draws++;
    s_combined = b->combiner != NULL;
    for (st = 0; st < 4; st++) {
        s_has_stage[st] = b->stages[st] != NULL;
        if (b->stages[st])
            s_stage[st] = *b->stages[st];
    }
}

static void be_flip(void) {}

static const Nv2aBackend s_backend = { be_clear, be_draw, be_flip, NULL, NULL };

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

enum { W = 16, H = 8, SURF = 0x8000, PITCH = W * 4, TEX = 0x4000 };

/* Stage `st`'s bump registers (nv2a_regs.h): MAT00, MAT01, MAT10, MAT11 at
 * 0x1B28, SCALE at 0x1B38, OFFSET at 0x1B3C. */
static void set_bump(int st, const float v[6])
{
    int i;
    for (i = 0; i < 4; i++)
        mf(0x1B28 + 0x40 * st + 4 * i, v[i]);
    mf(0x1B38 + 0x40 * st, v[4]);
    mf(0x1B3C + 0x40 * st, v[5]);
}

/* A 4x4 swizzled A8R8G8B8 texture on stage `st`. */
static void set_texture(int st)
{
    m(0x1B00 + 0x40 * st, TEX);                               /* OFFSET */
    m(0x1B04 + 0x40 * st, (0x06u << 8) | (2u << 20) | (2u << 24)); /* FORMAT */
}

static int same(float a, float b) { return a == b; }

int main(void)
{
    static const float matrix[16] = {
        8, 0, 0, 8,
        0, -4, 0, 4,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    static const float bump1[6] = { 0.5f, -0.25f, 0.25f, 0.75f, 2.0f, -1.0f };
    static const float bump2[6] = { -1.0f, 0.125f, 3.0f, -0.5f, 0.0f, 0.5f };
    unsigned i;

    m(0x0208, 0x0008);                          /* SET_SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, (uint32_t)W << 16);               /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);               /* CLIP_VERTICAL */
    m(0x020C, PITCH);                           /* SET_SURFACE_PITCH */
    m(0x0210, SURF);                            /* SET_SURFACE_COLOR_OFFSET */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, matrix[i]);          /* composite matrix */
    m(0x1E94, 0);                               /* fixed function */

    putf(0x2000, -1); putf(0x2004, -1); putf(0x2008, 0);
    putf(0x200C,  1); putf(0x2010, -1); putf(0x2014, 0);
    putf(0x2018,  0); putf(0x201C,  1); putf(0x2020, 0);
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));   /* v0: float3 */

    nv2a_backend_register(&s_backend);

    /* Stage 0 samples the (du, dv) map, stage 1 reads through it in mode 7,
     * stage 2 in mode 6; stage 3 is off. */
    for (i = 0; i < 3; i++)
        set_texture((int)i);
    set_bump(1, bump1);
    set_bump(2, bump2);
    m(0x1E70, 1u | (7u << 5) | (6u << 10));     /* SHADER_STAGE_PROGRAM */
    m(0x1E60, 1);                               /* COMBINER_CONTROL: 1 stage */
    m(0x0288, 0); m(0x028C, 0);                 /* final combiner */

    m(0x17FC, 5);                               /* BEGIN_END: triangles */
    m(0x1810, 2u << 24);                        /* DRAW_ARRAYS: 3 vertices */
    m(0x17FC, 0);

    CHECK(s_draws == 1);
    CHECK(s_combined);
    CHECK(s_has_stage[1] && s_has_stage[2]);
    if (s_has_stage[1]) {
        for (i = 0; i < 4; i++)
            CHECK(same(s_stage[1].bump_mat[i], bump1[i]));
        CHECK(same(s_stage[1].bump_scale, bump1[4]));
        CHECK(same(s_stage[1].bump_offset, bump1[5]));
    }
    if (s_has_stage[2]) {
        for (i = 0; i < 4; i++)
            CHECK(same(s_stage[2].bump_mat[i], bump2[i]));
        CHECK(same(s_stage[2].bump_scale, bump2[4]));
        CHECK(same(s_stage[2].bump_offset, bump2[5]));
    }

    if (!s_fail)
        printf("nv2a bump env: ok\n");
    return s_fail;
}
