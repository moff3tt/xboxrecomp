/* A back end that clears for itself is told the title's SET_CLEAR_RECT, so it
 * can clear that rectangle only. JSRF's graffiti picker clears each cell of
 * its 1024x1024 work image (surface clip on the whole image) just before
 * drawing into it; a back end that cleared the surface clip instead wiped
 * every cell but the last. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
#define FB 0x8000u

static uint32_t s_memory[MEM_BYTES / sizeof(uint32_t)];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;
static unsigned s_clears;
static Nv2aRenderState s_rs;
static Nv2aSurface s_surf;
static uint32_t s_flags;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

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
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void nv2a_gpu_progress_bump(void) {}

static void clear_surface(const Nv2aSurface *s, const Nv2aRenderState *rs,
                          uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    (void)argb; (void)zstencil;
    s_clears++;
    s_surf = *s;
    s_rs = *rs;
    s_flags = flags;
}
static void draw_surface(const Nv2aSurface *s, const Nv2aBatch *batch) { (void)s; (void)batch; }
static const Nv2aBackend s_backend = {clear_surface, draw_surface, NULL};

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }

int main(void)
{
    method(0x0208, 0x0003);         /* R5G6B5, as JSRF's work image */
    method(0x0200, 64u << 16);      /* clip 64 x 64 */
    method(0x0204, 64u << 16);
    method(0x020C, 128);            /* pitch */
    method(0x0210, FB);
    nv2a_backend_register(&s_backend);

    /* No rectangle sent yet: the back end is told so. */
    method(0x1D94, 0xF0);
    CHECK(s_clears == 1);
    CHECK((s_rs.clear_rect_set & 3) == 0);

    /* The lower half's cell: x 0..63, y 32..63. */
    method(0x1D98, 63u << 16 | 0);
    method(0x1D9C, 63u << 16 | 32);
    method(0x1D94, 0xF3);
    CHECK(s_clears == 2);
    CHECK((s_rs.clear_rect_set & 3) == 3);
    CHECK(s_rs.clear_rect_h == (63u << 16 | 0));
    CHECK(s_rs.clear_rect_v == (63u << 16 | 32));
    CHECK(s_flags == 0xF3);
    /* The surface clip still names the whole surface (the target's size). */
    CHECK(s_surf.width == 64 && s_surf.height == 64);

    nv2a_backend_register(NULL);
    if (!s_fail)
        puts("NV2A clear rect reaches the back end: ok");
    return s_fail;
}
