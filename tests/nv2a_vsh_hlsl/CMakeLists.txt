cmake_minimum_required(VERSION 3.20)
project(nv2a_vsh_hlsl_regression C)
enable_testing()
# The D3D11 back end's vertex-program translation (src/video/nv2a_vsh_hlsl.c)
# against the interpreter, on D3D11's WARP software device. Windows only.
if(WIN32)
    add_executable(nv2a-vsh-hlsl-test nv2a_vsh_hlsl_test.c
        ../../src/video/nv2a_vsh_hlsl.c ../../src/kernel/nv2a_vsh_interp.c)
    target_include_directories(nv2a-vsh-hlsl-test PRIVATE ../../src/kernel ../../src/video
                               ../../src)
    target_link_libraries(nv2a-vsh-hlsl-test PRIVATE d3d11 d3dcompiler dxguid)
    if(MSVC)
        target_compile_definitions(nv2a-vsh-hlsl-test PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME nv2a-vsh-hlsl COMMAND nv2a-vsh-hlsl-test)
endif()
