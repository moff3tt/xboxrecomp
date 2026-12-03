# SMAA

Enhanced Subpixel Morphological Antialiasing by Jorge Jimenez, Jose I.
Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez, from
https://github.com/iryoku/smaa (master), MIT licensed: see LICENSE.txt.

`SMAA.hlsl`, `Textures/AreaTex.h` and `Textures/SearchTex.h` are copied
unmodified. `embed.cmake` (ours) turns `SMAA.hlsl` into a C array at build
time; `nv2a_d3d11.c` supplies the porting macros (`SMAA_CUSTOM_SL`) and the
pass entry points, and runs SMAA 1x on the presented image
(`RECOMP_GPU_AA=smaa`).
