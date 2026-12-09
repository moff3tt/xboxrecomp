/*
 * NV2A render back-end interface.
 *
 * The pushbuffer executor (nv2a_pb_exec.c) decodes what a title asks the GPU
 * to do. By default it carries that out itself, on the CPU, into guest memory.
 * A game project can instead register a back end -- a D3D11 renderer, say --
 * and the executor hands it the work in already-decoded form:
 *
 *   surface state + clears, triangles (transformed to surface pixels, with
 *   per-vertex colour and texel-space UVs), the texture each batch samples,
 *   and the flip that ends a frame.
 *
 * Everything is called on the NV2A poll thread, one call at a time, so a back
 * end may create its window and device lazily on the first call and pump its
 * window messages from flip().
 *
 * Fixed-function, pre-transformed and vertex-program batches all arrive the
 * same way: the executor transforms fixed-function vertices itself, runs
 * vertex programs on the CPU (nv2a_vsh_interp.c) and clips at the near plane,
 * so a back end only ever sees surface pixels. Blend, depth, alpha, cull and
 * stencil state arrive in Nv2aRenderState.
 *
 * Unless the back end runs the transform itself: one that sets
 * program_ready() is offered each vertex-program and fixed-function batch
 * untransformed (Nv2aVshBatch: the program or the fixed-function state, c[],
 * where each attribute lives in guest memory, the triangle list's indices).
 * If it says yes the batch arrives with Nv2aBatch.program set and the back
 * end must transform, near-clip and fog exactly as the executor would; if no
 * (shader still compiling, say) the executor transforms it as above. Batches
 * the executor must see vertex by vertex -- c[] writes, frame
 * traces -- never go this way.
 *
 * Batches from the vertex-program and fixed-function paths also carry what
 * the register combiners need -- all four texture stages, the combiner state,
 * both vertex colours, every stage's coordinates and the fog factor -- so a
 * GPU back end can reproduce the CPU rasteriser's per-pixel result (see
 * xf_rows in nv2a_pb_exec.c). Screen-space batches leave `combiner` NULL and
 * mean "stage 0 texel * diffuse", as the CPU path draws them. Extend Nv2aBatch
 * when more matters rather than adding callbacks.
 */
#ifndef NV2A_BACKEND_H
#define NV2A_BACKEND_H

#include <stdint.h>

#include "nv2a_combiner.h"

/* The colour surface being drawn into, in real (anti-aliased) pixels.
 * aa_sx/aa_sy give the anti-aliasing factor, so width/aa_sx is the logical
 * size the title thinks it renders at (e.g. 640x480). */
typedef struct {
    uint32_t color_va;          /* guest address of pixel (0,0) */
    uint32_t width, height;     /* clip rectangle size, real pixels */
    uint32_t pitch;             /* bytes per row */
    uint32_t bytes_per_pixel;   /* 2 or 4 */
    uint32_t aa_sx, aa_sy;      /* 1 or 2 each */
    /* Where the clip rectangle starts, real pixels: vertices are relative to
     * pixel (0,0), not to the clip origin. A title can narrow the clip with
     * an offset (Burnout 3 does), so the drawable area is
     * [clip_x, clip_x+width) x [clip_y, clip_y+height). */
    uint32_t clip_x, clip_y;
    /* SET_SURFACE_FORMAT as sent: colour format in bits 0-3, zeta format in
     * bits 4-7 (1 Z16, 2 Z24S8), type in bits 8-11 (2 swizzled, log2 width
     * and height in bits 16-19 / 24-27). */
    uint32_t format;
    uint32_t swizzled;          /* type 2: pixels at Morton offsets */
    uint32_t zeta_format;       /* 1 Z16 (raw z 0..65535), 2 Z24S8 (0..2^24-1) */
} Nv2aSurface;

/* A texture as the title programmed it. uv in Nv2aVertex are in texels. */
typedef struct {
    uint32_t offset;            /* guest address of texel (0,0) */
    uint32_t width, height;
    uint32_t pitch;             /* linear formats only */
    uint32_t color;             /* NV097 colour-format code */
    uint32_t addr_u, addr_v;    /* NV097 wrap mode per axis (1 wrap, 3 clamp) */
    /* Mip levels stored after level 0 (the format word's MIPMAP_LEVELS; 1 for
     * a linear texture) and the raw SET_TEXTURE_FILTER word (MIN in bits
     * 16-23). A back end that ignores them samples level 0. */
    uint32_t levels, filter;
    /* Coordinates in texels rather than normalised: linear (pitch) formats.
     * Nv2aVertex.tex[] keeps the title's coordinates, so a back end that
     * samples with normalised coordinates divides by width/height for these. */
    uint32_t rect;
    uint32_t palette;           /* guest address of the CLUT, P8 formats */
    uint32_t border;            /* SET_TEXTURE_BORDER_COLOR (ARGB) */
    uint32_t border_color;      /* FORMAT selects the border colour */
    uint32_t cube;              /* six faces, each `face_stride` bytes apart */
    uint32_t face_stride;
    /* The stage's bump environment (SET_TEXTURE_SET_BUMP_ENV_MAT/SCALE/
     * OFFSET), for stage programs BUMPENVMAP (6) and BUMPENVMAP_LUMINANCE
     * (7): the previous stage's texel, read as signed (du, dv) from its blue
     * and green channels, moves this stage's coordinates by
     * (m00 du + m10 dv, m01 du + m11 dv); in mode 7 the colour is then
     * scaled by scale * L + offset, L being that texel's red channel. */
    float    bump_mat[4];       /* m00, m01, m10, m11 */
    float    bump_scale, bump_offset;
} Nv2aTexture;

/* Whether NV097 colour format `color` has no alpha channel, so a texel's
 * alpha reads as 1: R5G6B5, X1R5G5B5 and X8R8G8B8, swizzled and linear.
 * A back end that samples its own copy of a render target as the texture
 * (render to texture) must apply it: the copy's alpha is whatever the draws
 * into the target left there, which the title's format never shows. */
static inline int nv2a_tex_color_no_alpha(uint32_t color)
{
    switch (color) {
    case 0x03: case 0x05: case 0x07:       /* X1R5G5B5, R5G6B5, X8R8G8B8 */
    case 0x1C: case 0x11: case 0x1E:       /* their LIN_ twins */
        return 1;
    default:
        return 0;
    }
}

typedef struct {
    float    x, y, z;           /* surface pixels; z as the title produced it */
    float    rhw;               /* 1/w, 1 for pre-transformed batches */
    uint32_t diffuse;           /* 0xAARRGGBB */
    float    u, v;              /* texels */
    /* The full vertex outputs, set for batches whose `combiner` is non-NULL:
     * both colours as r,g,b,a in [0,1]; each stage's coordinate as the title
     * produced it (s,t,r,q -- not divided by q; normalised, or texels for a
     * `rect` texture); and the fog factor (1 = no fog), already through the
     * fog unit's equation. Interpolate them perspective-correct. */
    float    d0[4], d1[4];
    float    tex[4][4];
    float    fog;
} Nv2aVertex;

/* Render state as the title set it, in NV2A's own (OpenGL) enum values:
 * blend factors GL_ZERO/GL_ONE/0x300..0x308/0x8001..0x8004, equations
 * GL_FUNC_ADD 0x8006 etc., compare functions GL_NEVER 0x200 .. GL_ALWAYS 0x207.
 * color_mask uses NV2A's bytes: A 0x01000000, R 0x00010000, G 0x100, B 0x1. */
typedef struct {
    uint32_t blend_enable, blend_src, blend_dst, blend_eq, blend_color;
    uint32_t alpha_test_enable, alpha_func, alpha_ref;   /* ref 0..255 */
    uint32_t depth_test_enable, depth_func, depth_write;
    uint32_t color_mask;
    uint32_t cull_enable, cull_face, front_face;
    uint32_t zeta_va;                                    /* 0: no depth surface */
    float    depth_min, depth_max;                       /* SET_CLIP_MIN/MAX */
    /* SET_STENCIL_*: compare function as above; ops GL_KEEP 0x1E00, GL_ZERO 0,
     * GL_REPLACE 0x1E01, GL_INCR 0x1E02, GL_DECR 0x1E03, GL_INVERT 0x150A,
     * GL_INCR_WRAP 0x8507, GL_DECR_WRAP 0x8508. Reset values GL_ALWAYS, masks
     * 0xFF, GL_KEEP. A title can confine a pass to the pixels an earlier pass
     * marked (a full-screen quad that only marked pixels pass); a back end
     * that ignores these draws that pass over the whole surface. */
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_func_mask;
    uint32_t stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
    /* SET_CONTROL0 Z_PERSPECTIVE_ENABLE (bit 16): a w-buffer. The depth
     * tested and stored is the eye-space w, interpolated perspective-correct
     * across the triangle, in depth-buffer units (xemu psh.c), not z/w. A
     * title's menu can be laid out for it: JSRF's graffiti menu puts every
     * layer at nearly the same z/w and orders them by w. */
    uint32_t w_buffer;
    /* SET_POLY_OFFSET_FILL_ENABLE, SET_POLYGON_OFFSET_SCALE_FACTOR and _BIAS,
     * as GL's glPolygonOffset: a filled polygon's depth moves by
     * factor * its depth slope + units, in depth-buffer units (positive is
     * farther). Titles keep decals in front of the wall they lie on with it. */
    uint32_t poly_offset_fill;
    float    poly_offset_factor, poly_offset_units;
    /* SET_WINDOW_CLIP_TYPE and region 0 of SET_WINDOW_CLIP_HORIZONTAL /
     * _VERTICAL, raw: min in bits 0-11, max (inclusive) in bits 16-27, in
     * surface pixels. Type 0 keeps the pixels inside, 1 those outside. A
     * title can confine a pass to a panel with it: JSRF's character
     * select draws its left panel's contents larger than the panel and
     * leaves the window clip to trim them. */
    uint32_t window_clip_type, window_clip_h, window_clip_v;
    /* SET_CLEAR_RECT_HORIZONTAL / _VERTICAL, raw (min in bits 0-15, max
     * inclusive in bits 16-31, surface pixels), and which of the two have
     * been sent: bit 0 horizontal, bit 1 vertical. A colour clear covers
     * this rectangle only: JSRF's graffiti picker clears each cell of its
     * 1024x1024 work image just before drawing into it. */
    uint32_t clear_rect_h, clear_rect_v, clear_rect_set;
} Nv2aRenderState;

/* A vertex-program batch handed over untransformed, for a back end that runs
 * the program itself (Nv2aBackend.program_ready). Everything the executor's
 * own transform reads (nv2a_pb_exec.c program_inputs, nv2a_vsh_interp.c,
 * program_output_fixup, fog_factor) is here, so the back end can produce the
 * same per-vertex values the CPU path would have put in Nv2aVertex. */
#define NV2A_VSH_MAX_INSNS 136

typedef struct {
    /* 0: reads (0,0,0,1); 1: an array in guest memory; 2: `value`, the
     * attribute's current value (no array, SET_VERTEX_DATA*). */
    uint32_t mode;
    uint32_t type, size, stride;  /* NV097 type nibble, components, bytes */
    uint32_t offset;              /* guest address of element 0 */
    /* Array: host pointer to element `first`'s first byte, and the bytes
     * from there that the batch's indices reach. */
    const uint8_t *data;
    uint32_t bytes;
    float value[4];
} Nv2aVshAttr;

/* The fixed-function transform and lighting state a batch is drawn with
 * (nv2a_pb_exec.c ffp_vertex and lit_color, whose rules a back end follows),
 * set in Nv2aVshBatch.ffp for a fixed-function batch. Matrices are the 16
 * floats in method order: row i is m[4i..4i+3], applied as m * (x,y,z,w). */
typedef struct {
    float    composite[16];
    float    modelview[16];
    float    scene_ambient[3];
    float    material_alpha;
    uint32_t lit;                 /* lighting on, with a normal array */
    uint32_t light_mask;          /* SET_LIGHT_ENABLE_MASK: 2 bits a light */
    uint32_t color_material;      /* SET_COLOR_MATERIAL */
    uint32_t flip_normals;        /* RECOMP_FFP_FLIP_NORMALS */
    struct {
        float ambient[3], diffuse[3], direction[3], position[3];
        float range, attenuation[3];
    } light[8];
} Nv2aFfpState;

typedef struct {
    /* The program from its start slot to the FINAL instruction, as the
     * title uploaded it (nv2a_vsh_interp.c documents the encoding). NULL,
     * with `ffp` set, for a fixed-function batch: its inputs are then
     * position in attr[0], normal attr[2], colour attr[3] and texture
     * coordinates attr[9..12], whichever streams the executor took them
     * from. */
    const uint32_t (*program)[4];
    uint32_t length;
    const Nv2aFfpState *ffp;
    uint32_t inputs;              /* bit i: the program reads v[i] */
    const float (*constants)[4];  /* c[0..191] */
    Nv2aVshAttr attr[16];
    /* Triangle list of vertex indices, in the order the CPU path would
     * have drawn them (strip winding included); first/last bound them. */
    const uint32_t *indices;
    uint32_t index_count;
    uint32_t first, last;
    float aa_sx, aa_sy;           /* scale the program's x and y */
    uint32_t clip_near_z;         /* clip at z = c[59].z as well as w > 0 */
    uint32_t fog_enable, fog_mode;
    float fog_param[2];
    /* Screen box (x0, y0, x1, y1, surface pixels) of a batch of at most
     * NV2A_VSH_BOX_MAX vertices, transformed on the CPU as well, so the back
     * end can tell a full-screen quad (nv2a_d3d11.c hor_plus_squeeze). */
    uint32_t has_box;
    float box[4];
    float box_w[2];               /* with has_box: least and greatest clip w */
} Nv2aVshBatch;
#define NV2A_VSH_BOX_MAX 8

typedef struct {
    const Nv2aVertex  *vertices;    /* triangle list: count is a multiple of 3 */
    uint32_t           count;
    /* Set instead of `vertices` when the back end said program_ready() for
     * it: the back end transforms; count is program->index_count. */
    const Nv2aVshBatch *program;
    const Nv2aTexture *texture;     /* NULL: untextured */
    const Nv2aRenderState *state;
    /* NULL: draw texture * diffuse as above. Otherwise the register
     * combiners decide every pixel: stage i samples stages[i] (NULL when the
     * stage is unused or unusable -- it then reads as the CPU path's fallback)
     * by its mode in combiner->stage_program, and nv2a_rc_eval's rules mix
     * the results. Alpha test applies to the combiner output. */
    const Nv2aCombiner *combiner;
    const Nv2aTexture  *stages[4];
    uint32_t fog_color;             /* 0xAARRGGBB (already swapped from NV2A's ABGR) */
    uint32_t clip_plane_mode;       /* SET_SHADER_CLIP_PLANE_MODE, CLIPPLANE stages */
} Nv2aBatch;

typedef struct {
    /* flags: CLEAR_SURFACE bits (Z 0x1, stencil 0x2, colour 0xF0).
     * zstencil: SET_ZSTENCIL_CLEAR_VALUE (depth in the top 24 bits for Z24S8). */
    void (*clear)(const Nv2aSurface *s, const Nv2aRenderState *rs,
                  uint32_t flags, uint32_t argb, uint32_t zstencil);
    void (*draw)(const Nv2aSurface *s, const Nv2aBatch *b);
    void (*flip)(void);
    /* Optional: can the back end run this batch's vertex program itself? 1:
     * the executor sends the batch to draw() with `program` set and does no
     * transform of its own. 0 (not supported, or not compiled yet): the
     * executor transforms as usual. Only asked for register-combiner
     * batches. */
    int  (*program_ready)(const Nv2aVshBatch *vb);
    /* Optional, for checking program_ready's transform against the CPU's:
     * run the batch's program on the n vertices idx[] and return, per
     * vertex, position (after the x/y scale, w as the program left it),
     * diffuse, specular, the four texture coordinates and the fog factor in
     * .x -- what Nv2aVertex would carry. 0 if it could not. */
    int  (*program_check)(const Nv2aVshBatch *vb, const uint32_t *idx,
                          uint32_t n, float (*out)[8][4]);
} Nv2aBackend;

/* Register (or, with NULL, remove) the back end. Call before the title starts
 * submitting work; the executor must also be enabled (RECOMP_PB_EXEC). */
void nv2a_backend_register(const Nv2aBackend *backend);

/* Register a back end that must synchronize a surface into guest memory
 * before the flip's window snapshot or framebuffer dump. present_sync runs
 * synchronously on the executor thread and must complete pending GPU work and
 * readback before returning; it must not present a window. flip still runs
 * after the snapshot and dump. A NULL present_sync disables synchronization;
 * a NULL backend removes both registrations. A later nv2a_backend_register
 * call replaces both registrations. */
void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void));

/* Decode a whole texture to 0xAARRGGBB, row-major, width*height entries.
 * Handles every format the executor can sample (swizzled, linear, DXT).
 * Returns 0 if the format is not supported. */
int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out);

/* Bytes a texture occupies in guest memory: every mip level, and all six
 * faces of a cube. What a back end hashes to see whether the title changed
 * it. 0 for a format the executor cannot size. */
uint32_t nv2a_backend_texture_bytes(const Nv2aTexture *tex);

/* The surface a flip presents -- the one the last batch drew into, which by
 * the flip is no longer the bound one on a double-buffered title. For a back
 * end's flip() and present_sync, which are not told. Returns 0 when nothing
 * has been drawn. */
int nv2a_backend_presented(uint32_t *color_va, uint32_t *pitch);

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) values land: the guest VA
 * of the semaphore the title reads GPU progress from (for XDK D3D, the
 * pointer at device+0x30). The executor writes each release there once it
 * has executed everything before it -- which is
 * what lets D3D's fence waits and ring-space checks see real progress.
 *
 * ponytail: the title supplies the address instead of the executor resolving
 * the semaphore context DMA object through RAMIN. */
void nv2a_pb_set_semaphore_target(uint32_t guest_va);

/* GPU progress (xbox_memory_layout.c): a count bumped whenever the executor
 * acknowledges a PFB flush, advances DMA_GET or writes a semaphore release.
 * A hand-written replacement for a D3D GPU-wait loop reads it before testing
 * its condition and, if it must keep waiting, sleeps in
 * nv2a_gpu_progress_wait(seen, ms) until the count moves or ms pass, instead
 * of spinning a host core. RECOMP_GPU_WAIT=spin makes the wait a plain
 * yield. */
uint32_t nv2a_gpu_progress(void);
void     nv2a_gpu_progress_bump(void);
void     nv2a_gpu_progress_wait(uint32_t seen, uint32_t timeout_ms);

#endif /* NV2A_BACKEND_H */
