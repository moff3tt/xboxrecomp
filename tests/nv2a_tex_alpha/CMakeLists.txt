cmake_minimum_required(VERSION 3.20)
project(nv2a_tex_alpha_regression C)
enable_testing()
# Which NV097 texture formats read alpha as 1 (nv2a_backend.h): a back end
# sampling its own copy of a render target needs it.
add_executable(nv2a-tex-alpha-test nv2a_tex_alpha_test.c)
target_include_directories(nv2a-tex-alpha-test PRIVATE ../../src/kernel ../../src)
add_test(NAME nv2a-tex-alpha COMMAND nv2a-tex-alpha-test)
