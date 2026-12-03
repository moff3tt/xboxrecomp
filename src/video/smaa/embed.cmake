# Writes SMAA.hlsl into a C header as a byte array, so nv2a_d3d11.c can
# compile it at run time without the file beside the exe.
#   cmake -DIN=<SMAA.hlsl> -DOUT=<smaa_hlsl.h> -P embed.cmake
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUT}" "/* Generated from SMAA.hlsl by embed.cmake. */\nstatic const unsigned char s_smaa_hlsl[] = {${bytes}0x00};\n")
