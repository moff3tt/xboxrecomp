/*
 * NV2A vertex program -> HLSL vertex shader, for the D3D11 back end.
 *
 * The generated shader does what the executor's CPU transform does for one
 * vertex (nv2a_pb_exec.c program_inputs, nv2a_vsh_interp.c, then
 * program_output_fixup and fog_factor) and hands the pixel shader the same
 * values the CPU path puts in Nv2aVertex. See nv2a_vsh_hlsl.c.
 */
#ifndef NV2A_VSH_HLSL_H
#define NV2A_VSH_HLSL_H

#include <stddef.h>
#include <stdint.h>

/* One input's fetch, as baked into a shader: what nv2a_vsh_attr_key makes
 * from an Nv2aVshAttr, with NV2A_VSH_KEY_USED. 0 for an input the program
 * does not read. */
#define NV2A_VSH_KEY_MODE(k)    ((k) & 3u)          /* Nv2aVshAttr.mode */
#define NV2A_VSH_KEY_TYPE(k)    (((k) >> 4) & 15u)
#define NV2A_VSH_KEY_SIZE(k)    (((k) >> 8) & 15u)
#define NV2A_VSH_KEY_ALIGNED(k) (((k) >> 12) & 1u)  /* offset, stride % 4 == 0 */
#define NV2A_VSH_KEY_USED       (1u << 15)          /* set for every input read */

/* `ffp` for nv2a_vsh_hlsl: 0 for a vertex program; NV2A_VSH_FFP for the
 * fixed-function unit (program unused; inputs as Nv2aVshBatch describes),
 * with NV2A_VSH_FFP_LIT when it lights. Its state is in b4 (cbuffer Ffp:
 * composite and modelview rows, scene ambient + material alpha, uint4 light
 * mask / colour material / flip normals, then per light ambient, diffuse,
 * direction, position + range, attenuation). */
#define NV2A_VSH_FFP     1u
#define NV2A_VSH_FFP_LIT 2u

/* Bumped whenever the generated text changes, so on-disk shader caches made
 * by an older generator are not used. */
#define NV2A_VSH_HLSL_VERSION 14u   /* 14: g_ws.zw (screen offset) */

/* Writes the shader source for program[0..n) (n instructions, the last one
 * FINAL) with inputs fetched as attr_key[16] says. Entry points: "vs" (for
 * drawing) and "vs_check" (the values for Nv2aBackend.program_check, as
 * eight float4 TEXCOORD0-7). Register use:
 *   b0  float4 g_vp: 2/width, -2/height, 1/zmax (the back end's Draw cbuffer)
 *   b2  float4 C[192]: the program constants
 *   b3  per batch: uint4 g_at[16] (byte address of element 0, stride),
 *       float4 g_imm[16], float4 g_aa (x scale, y scale, near-z clip),
 *       float4 g_fog (two params), uint4 g_fogm (enable, mode)
 *   t8  ByteAddressBuffer of attribute bytes
 * Returns the length, or 0 if it did not fit in cap. */
size_t nv2a_vsh_hlsl(const uint32_t (*program)[4], uint32_t n,
                     const uint32_t attr_key[16], uint32_t ffp,
                     char *buf, size_t cap);

#endif
