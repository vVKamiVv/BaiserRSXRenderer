# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.20)
project(BaiserRSXRenderer VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include(FetchContent)
# Pinned to commits (tags can move); the tag each carries is named beside it.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
                          GIT_TAG 4efb4a0d95e8187a77f2574d197e6843e483c5bf)   # release-3.4.22
FetchContent_MakeAvailable(SDL3)

function(brr_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# The register file, vendored from ps3recomp (MIT): built as it is, with its own warning level.
add_library(brr_rsx_dispatch STATIC third_party/ps3recomp/rsx_dispatch.c)
target_include_directories(brr_rsx_dispatch PUBLIC third_party/ps3recomp)
# ps3recomp's runtime has its own copy of this file with the same C names, and a port links both: rename this
# copy's functions, for it and for every target that includes its header, so neither copy can stand in for the other.
set(BRR_RSX_DISPATCH_FUNCTIONS
    rsx_dispatch_init rsx_dispatch_method rsx_dispatch_seed_registers rsx_dispatch_seed_transform_constants
    rsx_dispatch_seed_transform_program rsx_dsp_clear_color rsx_dsp_clear_zstencil rsx_dsp_fragment_program
    rsx_dsp_get_index_array rsx_dsp_get_surface rsx_dsp_get_texture rsx_dsp_get_vertex_attr
    rsx_dsp_get_vertex_texture rsx_dsp_get_viewport rsx_dsp_restart_index rsx_dsp_restart_index_enabled
    rsx_dsp_shader_control rsx_dsp_vertex_data_base_index rsx_dsp_vertex_data_base_offset rsx_dsp_vertex_default
    rsx_dsp_vp_start)
foreach(fn IN LISTS BRR_RSX_DISPATCH_FUNCTIONS)
    target_compile_definitions(brr_rsx_dispatch PUBLIC ${fn}=brr_${fn})
endforeach()
if(MSVC)
    target_compile_options(brr_rsx_dispatch PRIVATE /W3 /utf-8)
    target_compile_definitions(brr_rsx_dispatch PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# The renderer. It needs nothing from ps3recomp at link time: everything arrives through the hook table and the
# guest-memory callback, so the replay host and the tests build without ps3recomp.
add_library(baiser_rsx STATIC src/brr.c src/capture.c src/surface.c src/program.c src/program_text.c src/vp_decode.c
                              src/fp_decode.c src/hlsl.c src/dxc.c src/shader_cache.c src/pipeline.c
                              src/state.c src/vertex.c)
target_include_directories(baiser_rsx PUBLIC include)
target_link_libraries(baiser_rsx PUBLIC SDL3::SDL3-static PRIVATE brr_rsx_dispatch)
brr_warnings(baiser_rsx)

# The helper program that compiles shaders. It must be beside every program that calls brr_dxc_open (src/dxc.h).
add_executable(brr_shader_compiler src/shader_compiler.c)
target_link_libraries(brr_shader_compiler PRIVATE SDL3::SDL3-static)
brr_warnings(brr_shader_compiler)
add_dependencies(baiser_rsx brr_shader_compiler) # so a build of only the port's own program makes it too

# ps3recomp with this repository's patches/ps3recomp applied, built here with its host harness as a test. ps3recomp
# builds only with clang-cl on Windows: configure with -T ClangCL (Visual Studio) or the clang-cl compilers.
set(BRR_PS3RECOMP_DIR "" CACHE PATH "A patched ps3recomp checkout, to build and test with the renderer")
if(BRR_PS3RECOMP_DIR)
    enable_language(CXX)
    set(PS3RECOMP_RSX_BAISER ON CACHE BOOL "" FORCE)
    add_subdirectory("${BRR_PS3RECOMP_DIR}" ps3recomp)
endif()

# The ps3recomp backend entry points (src/ps3recomp_glue.c), whenever ps3recomp is part of the build: added by
# BRR_PS3RECOMP_DIR above, or a port that added ps3recomp before this directory.
if(TARGET ps3recomp_runtime)
    add_library(baiser_rsx_ps3recomp STATIC src/ps3recomp_glue.c)
    target_link_libraries(baiser_rsx_ps3recomp PUBLIC baiser_rsx PRIVATE ps3recomp_runtime)
    brr_warnings(baiser_rsx_ps3recomp)
endif()

option(BRR_BUILD_TESTS "Build the replay host and the tests" ON)
if(BRR_BUILD_TESTS)
    # PNG reading and writing for the golden images (public domain or MIT).
    FetchContent_Declare(stb GIT_REPOSITORY https://github.com/nothings/stb.git
                             GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7)
    FetchContent_MakeAvailable(stb)

    add_executable(brr_replay tools/brr_replay.c tools/image.c)
    target_include_directories(brr_replay SYSTEM PRIVATE "${stb_SOURCE_DIR}")
    target_link_libraries(brr_replay PRIVATE baiser_rsx)
    brr_warnings(brr_replay)

    add_executable(brr_scenes tests/scenes.c tools/image.c)
    target_include_directories(brr_scenes SYSTEM PRIVATE "${stb_SOURCE_DIR}")
    target_include_directories(brr_scenes PRIVATE tools third_party/ps3recomp) # rsx_tiling.h for the tiled scene
    target_link_libraries(brr_scenes PRIVATE baiser_rsx)
    brr_warnings(brr_scenes)

    enable_testing()
    set(_scene_dir "${CMAKE_CURRENT_BINARY_DIR}/scenes")
    add_test(NAME make_scenes COMMAND brr_scenes "${_scene_dir}")
    set_tests_properties(make_scenes PROPERTIES FIXTURES_SETUP scenes)
    file(GLOB _goldens CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/*.png")
    foreach(g ${_goldens})
        get_filename_component(s "${g}" NAME_WE)
        if(s STREQUAL "draw" AND NOT WIN32)
            continue() # no DXC (below)
        endif()
        add_test(NAME scene_${s}
                 COMMAND brr_replay "${_scene_dir}/${s}.brrc" --golden "${g}" --out "${_scene_dir}/${s}.png")
        set_tests_properties(scene_${s} PROPERTIES FIXTURES_REQUIRED scenes)
    endforeach()

    # Render targets and guest memory, with guest memory in the test process.
    add_executable(brr_memory_test tests/memory.c)
    target_link_libraries(brr_memory_test PRIVATE baiser_rsx)
    target_include_directories(brr_memory_test PRIVATE third_party/ps3recomp) # rsx_tiling.h, the tests' tile formula
    brr_warnings(brr_memory_test)
    add_test(NAME memory COMMAND brr_memory_test)

    # Vertex and fragment program decoding, with no GPU.
    add_executable(brr_program_test tests/programs.c tests/program_vp.c tests/program_fp.c tests/program_common.c)
    target_link_libraries(brr_program_test PRIVATE baiser_rsx)
    target_include_directories(brr_program_test PRIVATE src)
    brr_warnings(brr_program_test)
    add_test(NAME programs COMMAND brr_program_test)

    # Vertex formats, primitives and draw state, with no GPU.
    add_executable(brr_draw_state_test tests/draw_state.c)
    target_link_libraries(brr_draw_state_test PRIVATE baiser_rsx brr_rsx_dispatch)
    target_include_directories(brr_draw_state_test PRIVATE src)
    brr_warnings(brr_draw_state_test)
    add_test(NAME draw_state COMMAND brr_draw_state_test)

    # The HLSL emitter: programs compiled by DXC, drawn on the GPU and read back. shortcut: Windows only, because
    # Microsoft's archive for Linux is not pinned yet; add it when a Linux build is checked.
    if(WIN32)
        if(POLICY CMP0135)
            cmake_policy(SET CMP0135 NEW) # extracted files get the time of extraction
        endif()
        FetchContent_Declare(dxc
            URL https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.10.2611/dxc_2026_11_26.zip
            URL_HASH SHA256=c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113)
        FetchContent_MakeAvailable(dxc)
        if(CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "ARM64")
            set(_dxc_arch arm64)
        else()
            set(_dxc_arch x64)
        endif()
        add_executable(brr_hlsl_test tests/hlsl.c)
        target_link_libraries(brr_hlsl_test PRIVATE baiser_rsx brr_rsx_dispatch)
        target_include_directories(brr_hlsl_test PRIVATE src)
        brr_warnings(brr_hlsl_test)
        add_custom_command(TARGET brr_shader_compiler POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                           "${dxc_SOURCE_DIR}/bin/${_dxc_arch}/dxcompiler.dll" "$<TARGET_FILE_DIR:brr_shader_compiler>")
        add_test(NAME hlsl COMMAND brr_hlsl_test)

        # Draws through the hooks, with guest memory in the test process.
        add_executable(brr_draw_test tests/draw.c)
        target_link_libraries(brr_draw_test PRIVATE baiser_rsx)
        target_include_directories(brr_draw_test PRIVATE third_party/ps3recomp) # rsx_tiling.h, as above
        brr_warnings(brr_draw_test)
        add_test(NAME draw COMMAND brr_draw_test)
    endif()

    # A record whose size wraps in 32 bits must be refused, not read past the end of the file.
    add_test(NAME capture_bad_record COMMAND brr_replay "${_scene_dir}/bad_record.brrc")
    set_tests_properties(capture_bad_record PROPERTIES FIXTURES_REQUIRED scenes PASS_REGULAR_EXPRESSION "is cut short")
    # A memory record past the end of RSX memory must be refused, not allocated up to.
    add_test(NAME capture_far_record COMMAND brr_replay "${_scene_dir}/far_record.brrc")
    set_tests_properties(capture_far_record PROPERTIES FIXTURES_REQUIRED scenes
                         PASS_REGULAR_EXPRESSION "is outside RSX memory")
    # The shader dump on hand-written programs: one of each kind printed, and each refusal named, with no crash.
    foreach(t dump far noend start target)
        add_test(NAME ucode_${t} COMMAND brr_replay "${_scene_dir}/ucode_${t}.brrc")
        set_tests_properties(ucode_${t} PROPERTIES FIXTURES_REQUIRED scenes ENVIRONMENT BRR_SHADER_DUMP=1)
    endforeach()
    set(_dump_re "vertex program [0-9a-f]+:.*sca RCP R0\\.xyzw\\+o\\[1\\], R4\\.xxxx.*")
    string(APPEND _dump_re "fragment program [0-9a-f]+:.*MOVR R0\\.xyzw, k0\\.xyzw")
    # brr_replay runs the capture twice, each run from "[brr] GPU driver": a second print of a program within one
    # run (no "GP" between) means the slot-300 draw was not recognised as the program already printed.
    set(_twice_re "vertex program [0-9a-f]+:([^G]|G[^P])*vertex program [0-9a-f]+:")
    string(APPEND _twice_re "|fragment program [0-9a-f]+:([^G]|G[^P])*fragment program [0-9a-f]+:")
    set_tests_properties(ucode_dump PROPERTIES PASS_REGULAR_EXPRESSION "${_dump_re}")
    set_tests_properties(ucode_dump PROPERTIES FAIL_REGULAR_EXPRESSION "${_twice_re}")
    set_tests_properties(ucode_far PROPERTIES PASS_REGULAR_EXPRESSION "reaches unmapped guest memory")
    set_tests_properties(ucode_noend PROPERTIES
                         PASS_REGULAR_EXPRESSION "fragment program is not decoded: .*no END within")
    set_tests_properties(ucode_start PROPERTIES
                         PASS_REGULAR_EXPRESSION "vertex program is not decoded: .*past slot 543")
    # Both stages refuse the draw with the same code: each must say so, under its own name.
    set(_target_re "vertex program is not decoded: a branch or block target lies outside the program.*")
    string(APPEND _target_re "fragment program is not decoded: a branch or block target lies outside the program")
    set_tests_properties(ucode_target PROPERTIES PASS_REGULAR_EXPRESSION "${_target_re}")

    # ps3recomp's own clear scene, through the walker, the hooks and the renderer.
    if(TARGET ps3recomp_host)
        add_test(NAME ps3recomp_host_clear COMMAND ps3recomp_host)
        set_tests_properties(ps3recomp_host_clear PROPERTIES ENVIRONMENT "BRR_HEADLESS=1")
    endif()
    # The hook table the patch adds to ps3recomp must be this repository's, byte for byte.
    if(BRR_PS3RECOMP_DIR)
        add_test(NAME patch_hooks_header COMMAND "${CMAKE_COMMAND}" -E compare_files
                 "${CMAKE_CURRENT_SOURCE_DIR}/include/brr/rsx_raw_hooks.h"
                 "${BRR_PS3RECOMP_DIR}/libs/video/rsx_raw_hooks.h")
    endif()
endif()
