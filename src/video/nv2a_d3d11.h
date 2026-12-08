/* D3D11 render back end for the NV2A pushbuffer executor (nv2a_d3d11.c). */
#ifndef XBOX_NV2A_D3D11_H
#define XBOX_NV2A_D3D11_H

/* Registers the back end when RECOMP_GPU=d3d11 is set (Windows only; a no-op
 * elsewhere and otherwise). Call before the title submits work, and before
 * the framebuffer window opens. Returns 1 when registered. */
int nv2a_d3d11_install(void);

/* RECOMP_HANG_DUMP: called for each thread after its stack is printed, with
 * the symbol of its innermost frame and its host CONTEXT (the thread is
 * suspended), then once with (NULL, NULL) at the end of the dump. For a
 * title's own diagnostics: what the stuck thread was waiting on. */
typedef void (*Nv2aHangHook)(const char *top_symbol, const void *context);
void nv2a_d3d11_set_hang_hook(Nv2aHangHook fn);

/* Hor+ (RECOMP_VIDEO_HOR_PLUS): turns the 4:3 frame clip of full-height
 * flat draws (hor_plus_frame_only) on or off at run time. On until a call
 * says otherwise. For a title patch that knows when such draws are screen
 * furniture (JSRF: only on the title screen) and wants 3D left alone the
 * rest of the time. Takes effect for the draws the GPU executes from then
 * on, which may be up to a frame behind the CPU. */
void nv2a_d3d11_hor_plus_frame(int on);

#endif
