# Shared FMV player: Media Foundation decode onto a D3D8 texture.
add_library(xbox_video STATIC
    video_player.c
    video_pump.c
    fb_present.c
)
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
# xbox_input: the windows record keys in its key table (keyboard.c).
# xbox_nv2a: the window scans out the PVIDEO overlay (nv2a_mmio_hook.c).
target_link_libraries(xbox_video PUBLIC xbox_input xbox_nv2a)
if(TARGET xbox_d3d8)
    target_link_libraries(xbox_video PUBLIC xbox_d3d8)
endif()
if(WIN32)
    # gpu_present.c: the framebuffer window's D3D11 presenter.
    # nv2a_d3d11.c: the NV2A render back end (RECOMP_GPU=d3d11), and
    # nv2a_vsh_hlsl.c the vertex-program translation it runs programs with.
    target_sources(xbox_video PRIVATE gpu_present.c nv2a_d3d11.c nv2a_vsh_hlsl.c tex_pack.c)
    # SMAA (smaa/, MIT): its HLSL is embedded as a C array for the back end.
    set(SMAA_HLSL_H ${CMAKE_CURRENT_BINARY_DIR}/smaa_hlsl.h)
    add_custom_command(OUTPUT ${SMAA_HLSL_H}
        COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/smaa/SMAA.hlsl
                -DOUT=${SMAA_HLSL_H} -P ${CMAKE_CURRENT_SOURCE_DIR}/smaa/embed.cmake
        DEPENDS smaa/SMAA.hlsl smaa/embed.cmake
        COMMENT "Embedding SMAA.hlsl")
    target_sources(xbox_video PRIVATE ${SMAA_HLSL_H})
    target_include_directories(xbox_video PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(xbox_video PUBLIC mfplat mfreadwrite mfuuid mf ole32
                          d3d11 dxgi dxguid d3dcompiler windowscodecs uuid)
else()
    # The framebuffer window on POSIX hosts: SDL2, on the process main thread
    # (fb_present_sdl.c), which then also pumps the events the game
    # controllers are read from.
    find_package(SDL2 REQUIRED)
    target_sources(xbox_video PRIVATE fb_present_sdl.c)
    target_link_libraries(xbox_video PUBLIC SDL2::SDL2)
endif()
