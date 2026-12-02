/* D3D11 render back end for the NV2A pushbuffer executor (nv2a_d3d11.c). */
#ifndef XBOX_NV2A_D3D11_H
#define XBOX_NV2A_D3D11_H

/* Registers the back end when RECOMP_GPU=d3d11 is set (Windows only; a no-op
 * elsewhere and otherwise). Call before the title submits work, and before
 * the framebuffer window opens. Returns 1 when registered. */
int nv2a_d3d11_install(void);

#endif
