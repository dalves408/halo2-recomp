# Android (ARM64) experiment, local branch `android` only -- not for release.
#
# Step 1: the Linux dedicated server (linux-server/: the game with no window, no graphics, no sound, but the full
# NV2A pushbuffer walk) built for arm64-v8a with the NDK, run from `adb shell` on the tablet, to measure what the
# game's own CPU work costs there before any renderer or APK exists.
#
#   cmake -S android -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 \
#     -DH2_OPENSSL=<prefix of an android-arm64 static OpenSSL> -DH2_RECOMP_DIR=<halo2-native-tu15/src/recomp of a work tree>
#
# src/recomp (the generated code) is made from the player's own XBE and never committed, so it comes from a work tree.
cmake_minimum_required(VERSION 3.20)
project(h2android C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT ANDROID)
    message(FATAL_ERROR "android/ is built with the NDK toolchain file")
endif()

set(H2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(H2_SERVER "${H2_ROOT}/linux-server")
set(H2_RECOMP_DIR "/mnt/c/Recomp/Halo2-Insig/halo2-native-tu15/src/recomp" CACHE PATH "src/recomp of a work tree (generated code)")
set(H2_OPENSSL "/root/h2a/openssl" CACHE PATH "android-arm64 static OpenSSL prefix")
set(XBOXRECOMP_DIR "${H2_ROOT}/../xboxrecomp-toolkit" CACHE PATH "Path to the xboxrecomp toolkit root directory")
set(XBOXRECOMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
# find_package(OpenSSL) in the toolkit: the android-arm64 static build (the NDK toolchain searches only its sysroot
# and CMAKE_FIND_ROOT_PATH)
set(OPENSSL_ROOT_DIR ${H2_OPENSSL})
set(OPENSSL_USE_STATIC_LIBS TRUE)
list(APPEND CMAKE_FIND_ROOT_PATH ${H2_OPENSSL})
# SDL2 (the toolkit's audio/input/video link it; the headless server never opens it): a static android-arm64 build
set(H2_SDL2 "/root/h2a/sdl2" CACHE PATH "android-arm64 static SDL2 prefix")
set(SDL2_DIR ${H2_SDL2}/lib/cmake/SDL2)
list(APPEND CMAKE_FIND_ROOT_PATH ${H2_SDL2})
# no OpenGL D3D8 layer: the server draws nothing (and there is no libepoxy here)
set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "" FORCE)
# xboxrecomp.h includes d3d8_xbox.h even with the D3D8 layer off
include_directories(${XBOXRECOMP_DIR}/src/d3d)
# bionic's FORTIFY memcpy/memset are overloadable and reject the volatile guest pointers (XBOX_PTR) the code passes
string(APPEND CMAKE_C_FLAGS " -U_FORTIFY_SOURCE")
# System Link runs one simulation on every machine (the game checks an update seed each tick): the maths must round
# like the x86 builds. Clang on arm64 fuses a*b+c into one fmadd (one rounding, not two) unless told not to.
string(APPEND CMAKE_C_FLAGS " -ffp-contract=off")
string(APPEND CMAKE_CXX_FLAGS " -ffp-contract=off")
# line tables only (no code change; the APK copy is stripped): simpleperf names inlined functions and lines
string(APPEND CMAKE_C_FLAGS " -gline-tables-only")
string(APPEND CMAKE_CXX_FLAGS " -gline-tables-only")
# H2_TLS_IE: the guest registers (__thread) with initial-exec access. In libmain.so (loaded by the app at run time)
# the default is TLS descriptors through the loader's dynamic resolver: a call on every register access.
option(H2_TLS_IE "initial-exec TLS for the guest registers" OFF)
if(H2_TLS_IE)
    string(APPEND CMAKE_C_FLAGS " -ftls-model=initial-exec")
    string(APPEND CMAKE_CXX_FLAGS " -ftls-model=initial-exec")
endif()
# H2_TLS_LD (off): local-dynamic TLS instead. Initial-exec is refused by Android's loader in a dlopen'ed
# library, and each guest register is its own TLS descriptor, so a recompiled function called the loader's resolver
# once per register it touched (13% of the game thread on a Moto G Stylus and the X55). Local-dynamic resolves the
# module's TLS block once per function and reaches every register at a link-time offset from it. LLVM generates it
# on AArch64 only with -aarch64-elf-ldtls-generation; -Bsymbolic keeps the registers non-preemptible for the linker.
option(H2_TLS_LD "local-dynamic TLS for the guest registers (needs a linker with AArch64 TLSLD relocations; NDK r27c lld has none)" OFF)
if(H2_TLS_LD AND NOT H2_TLS_IE)
    string(APPEND CMAKE_C_FLAGS " -ftls-model=local-dynamic -mllvm -aarch64-elf-ldtls-generation=1")
    string(APPEND CMAKE_CXX_FLAGS " -ftls-model=local-dynamic -mllvm -aarch64-elf-ldtls-generation=1")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " -Wl,-Bsymbolic")
endif()
# H2_REGS_STRUCT: all guest registers of a thread in one structure (recomp_regs.h): one loader call a function instead
# of one a register. Cairo Station's opening on a Helio G99: 42.2 -> 46.3 fps (2026-12-25).
option(H2_REGS_STRUCT "guest registers in one thread-local structure" ON)
if(H2_REGS_STRUCT)
    string(APPEND CMAKE_C_FLAGS " -include ${XBOXRECOMP_DIR}/include/xbox/recomp_regs.h -mllvm -tls-load-hoist")
    string(APPEND CMAKE_CXX_FLAGS " -include ${XBOXRECOMP_DIR}/include/xbox/recomp_regs.h -mllvm -tls-load-hoist")
endif()
# Calls between this library's own functions bind inside it: every function is exported (default visibility), so
# a call from one source file to another went through a PLT stub and the GOT (3-5% of each busy thread on the X55,
# 2026-12-14). Nothing outside libmain.so replaces its functions.
string(APPEND CMAKE_SHARED_LINKER_FLAGS " -Wl,-Bsymbolic-functions")
# phones with 16 KB memory pages (Android 15 on); Android 17 warns at the start of an app without it
string(APPEND CMAKE_SHARED_LINKER_FLAGS " -Wl,-z,max-page-size=16384")
# H2_PGO: profile-guided optimization. "use" (default) compiles with android/pgo.profdata: which code runs most, recorded
# while the game was played (Unisoc T7280, 2026-12-25: +7% fps in play). "record" builds the app that records
# (android/pgo_record.c: data/pgo-*.profraw every 20 s; merge them with the NDK's llvm-profdata merge). "off": neither.
# A function changed since the recording is compiled as without one; record again before a release if much has changed.
set(H2_PGO "use" CACHE STRING "profile-guided optimization: use, record or off")
set(H2_PGO_FILE ${CMAKE_CURRENT_SOURCE_DIR}/pgo.profdata)
if(H2_PGO STREQUAL "record")
    set(_pgo "-fprofile-generate")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " -fprofile-generate")
    string(APPEND CMAKE_EXE_LINKER_FLAGS " -fprofile-generate")
elseif(H2_PGO STREQUAL "use" AND EXISTS ${H2_PGO_FILE})
    set(_pgo "-fprofile-use=${H2_PGO_FILE} -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -Wno-backend-plugin")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${H2_PGO_FILE})
endif()
if(_pgo)
    # static functions are recorded under file name + name, not the full path of the folder the recording was built in
    set(_pgo "${_pgo} -mllvm -static-func-full-module-prefix=false")
    string(APPEND CMAKE_C_FLAGS " ${_pgo}")
    string(APPEND CMAKE_CXX_FLAGS " ${_pgo}")
endif()
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB H2_GEN_SOURCES CONFIGURE_DEPENDS "${H2_RECOMP_DIR}/gen/*.c")
# H2_GEN_OVERRIDE_DIR: a generated file there (same name) replaces the work tree's copy: traces in a few files
# without touching the work tree or rebuilding the rest (the Android relaunch hunt, 2026-12-10)
set(H2_GEN_OVERRIDE_DIR "" CACHE PATH "folder of edited generated files")
if(H2_GEN_OVERRIDE_DIR)
  file(GLOB _h2_over "${H2_GEN_OVERRIDE_DIR}/*.c")
  foreach(_f ${_h2_over})
    get_filename_component(_n ${_f} NAME)
    list(REMOVE_ITEM H2_GEN_SOURCES "${H2_RECOMP_DIR}/gen/${_n}")
    list(APPEND H2_GEN_SOURCES ${_f})
  endforeach()
endif()
add_library(h2_gen OBJECT ${H2_GEN_SOURCES})
target_include_directories(h2_gen PRIVATE ${H2_ROOT}/src ${H2_RECOMP_DIR} ${H2_RECOMP_DIR}/gen ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
target_compile_options(h2_gen PRIVATE -w -include stdint.h)
# the same sin, cos, atan2... bits on every system (src/coremath/README.md)
include(${H2_ROOT}/src/coremath/coremath.cmake)
target_compile_options(h2_gen PRIVATE "SHELL:-include ${H2_COREMATH_HEADER}")
set_property(SOURCE ${H2_ROOT}/src/h2_coop.c APPEND PROPERTY COMPILE_DEFINITIONS H2_COREMATH=1)

set(H2_SERVER_SOURCES
    ${H2_ROOT}/src/recomp_manual.c
    ${H2_ROOT}/src/h2_switch_cases.c
    ${H2_ROOT}/src/h2_coop.c
    ${H2_ROOT}/src/h2_coop_net.c
    ${H2_ROOT}/src/h2_diag.c
    ${H2_ROOT}/src/h2_server.c
    ${H2_ROOT}/src/h2_bot.c
    ${H2_ROOT}/src/h2_bot_p2.c
    ${H2_ROOT}/src/h2_bot_p3.c
    ${H2_ROOT}/src/h2_bot_p4.c
    ${H2_ROOT}/src/h2_interp.c
    ${H2_ROOT}/src/h2_taps.c
    ${H2_ROOT}/src/h2_pace.c
    ${H2_ROOT}/src/h2_aim_assist.c
    ${H2_ROOT}/src/h2_checkpoint.c
    ${H2_ROOT}/src/h2_account.c
    ${H2_ROOT}/src/h2_content.c
    ${H2_ROOT}/src/h2_maps.c
    ${H2_ROOT}/src/h2_release.c
    ${H2_ROOT}/src/h2_lang.c
    ${H2_ROOT}/src/h2_voices.c
    ${H2_SERVER}/compat/win_shim.c
    ${H2_SERVER}/server_stubs.c
    ${H2_ROOT}/src/gpu/vsh_hlsl.c
    ${H2_ROOT}/src/gpu/rc_hlsl.c
    ${H2_SERVER}/server_main.c
    ${H2_SERVER}/tray_linux.c
    ${H2_SERVER}/disc_setup.c
)
find_package(OpenSSL REQUIRED)
# the generated code's work tree may call hooks this branch does not have yet (h2_buttons.c, 2026-12-14):
# empty ones (android/hooks_stub.c) until the branch has that file
if(NOT EXISTS ${H2_ROOT}/src/h2_buttons.c)
  list(APPEND H2_SERVER_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/hooks_stub.c)
endif()
add_executable(h2server ${H2_SERVER_SOURCES} ${H2_COREMATH_OBJECTS} $<TARGET_OBJECTS:h2_gen>)
include(${H2_ROOT}/cmake/h2_embed.cmake)
h2_embed(h2server ${H2_ROOT})
target_include_directories(h2server BEFORE PRIVATE ${H2_SERVER}/compat)
target_include_directories(h2server PRIVATE ${H2_ROOT}/src ${H2_RECOMP_DIR} ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel
    ${H2_SERVER} ${H2_OPENSSL}/include)
target_compile_definitions(h2server PRIVATE H2_LINUX_SERVER=1 H2_ANDROID=1)
target_compile_options(h2server PRIVATE -Wno-deprecated-declarations -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-pointer-sign)
target_link_libraries(h2server PRIVATE xboxrecomp OpenSSL::Crypto m dl log c++_static c++abi)  # c++: static SDL2s hidapi
# Step 2: the PC renderer on Vulkan (src/gpu/vk), drawn with H2_GPU=1. H2_SHADERC: the NDK's shaderc sources built
# with ndk-build (libshaderc_combined: glslang with HLSL, SPIRV-Tools), e.g. a copy of $NDK/sources/third_party/shaderc.
set(H2_SHADERC "" CACHE PATH "shaderc source tree built with ndk-build (obj/local/arm64-v8a/libshaderc_combined.a)")
if(H2_SHADERC)
    # The direct Vulkan renderer (src/gpu/vk/vk_backend.c on vk_core; no D3D anywhere: VKR_NO_D3D)
    enable_language(CXX)
    set(VK_DIR ${H2_ROOT}/src/gpu/vk)
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/vk_backend.c
        COMMAND python3 ${VK_DIR}/port/assemble.py ${CMAKE_BINARY_DIR}/vk_backend.c
        DEPENDS ${VK_DIR}/port/part1.c ${VK_DIR}/port/part2.c ${VK_DIR}/port/part3.c ${VK_DIR}/port/part4.c
                ${VK_DIR}/port/part5.c ${VK_DIR}/port/part6.c ${VK_DIR}/port/assemble.py)
    add_library(h2_vk OBJECT
        ${CMAKE_BINARY_DIR}/vk_backend.c ${VK_DIR}/vk_core.c ${VK_DIR}/vk_output.c ${VK_DIR}/vk_helpers.c ${VK_DIR}/vk_smaa.c ${VK_DIR}/vk_bc.c
        ${VK_DIR}/vk_win.c ${VK_DIR}/vk_stubs.c ${VK_DIR}/vk_tex_pack.c ${VK_DIR}/vk_etc.c
        ${H2_ROOT}/src/gpu/render_scale.c ${H2_ROOT}/src/gpu/texture_decode.c ${H2_ROOT}/src/gpu/shader_cache.c
        ${H2_ROOT}/src/perf_counters.c)
    target_include_directories(h2_vk BEFORE PRIVATE ${H2_SERVER}/compat)
    target_include_directories(h2_vk PRIVATE ${VK_DIR} ${H2_ROOT}/src ${H2_ROOT}/src/gpu ${H2_RECOMP_DIR}
        ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel ${XBOXRECOMP_DIR}/src/d3d
        ${XBOXRECOMP_DIR}/src/video)
    target_compile_definitions(h2_vk PRIVATE H2_LINUX_SERVER=1 H2_ANDROID=1 H2_VULKAN=1 VKR_NO_D3D=1 VKD_BACKEND_TU=1)
    target_compile_options(h2_vk PRIVATE -w -include ${VK_DIR}/include/vk_prelude.h)
    # the shader generators' Vulkan-only guards (window-clip loop cap, vertex position guard)
    set_source_files_properties(${H2_ROOT}/src/gpu/vsh_hlsl.c ${H2_ROOT}/src/gpu/rc_hlsl.c PROPERTIES COMPILE_DEFINITIONS VKR_NO_D3D=1)
    add_library(h2_vk_hlsl OBJECT ${VK_DIR}/vk_hlsl.cpp)
    target_compile_definitions(h2_vk_hlsl PRIVATE ENABLE_HLSL=1 ENABLE_OPT=1 VKD_SHADERC=1)
    target_include_directories(h2_vk_hlsl PRIVATE ${VK_DIR} ${H2_SHADERC}/third_party/glslang
        ${H2_SHADERC}/libshaderc_util/include ${H2_SHADERC}/third_party/spirv-tools/include)
    target_sources(h2server PRIVATE $<TARGET_OBJECTS:h2_vk> $<TARGET_OBJECTS:h2_vk_hlsl>)
    target_compile_definitions(h2server PRIVATE H2_VULKAN=1)
    target_link_libraries(h2server PRIVATE ${H2_SHADERC}/obj/local/arm64-v8a/libshaderc_combined.a vulkan)
endif()

# H2_APP: the playable app -- libmain.so for SDL2's SDLActivity (android/app: the APK): the game itself (server_main.c
# with H2_APP: not the server), the Vulkan renderer presenting to the window, SDL2 controllers and sound.
option(H2_APP "build libmain.so for the Android app" OFF)
if(H2_APP AND H2_SHADERC)
    # the hi-res texture pack the app's installer downloads (app_texpack.c): the PC installers' list,
    # installer/texture_payload.iss, as texture_payload_app.h (narrow strings)
    file(STRINGS ${H2_ROOT}/installer/texture_payload.iss _tp_lines REGEX "^#define ")
    foreach(_tp_line IN LISTS _tp_lines)
        if(_tp_line MATCHES "^#define ([A-Za-z0-9]+) (.*)$")
            set(_TP_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
        endif()
    endforeach()
    set(_tp_urls "")
    set(_tp_shas "")
    set(_tp_bytes "")
    foreach(_i RANGE 1 ${_TP_TexturePartCount})
        string(APPEND _tp_urls "${_TP_TextureURL${_i}}, ")
        string(APPEND _tp_shas "${_TP_TextureSHA256${_i}}, ")
        string(APPEND _tp_bytes "${_TP_TextureBytes${_i}}ull, ")
    endforeach()
    file(WRITE ${CMAKE_BINARY_DIR}/generated/texture_payload_app.h
"/* Generated by android/CMakeLists.txt from installer/texture_payload.iss; do not edit. */
#pragma once
#define TP_VERSION ${_TP_TextureVersion}
#define TP_EXTRACTED_BYTES ${_TP_TextureExtractedBytes}ull
#define TP_PARTS ${_TP_TexturePartCount}
static const char *const TP_URLS[TP_PARTS] = { ${_tp_urls}};
static const char *const TP_SHAS[TP_PARTS] = { ${_tp_shas}};
static const unsigned long long TP_BYTES[TP_PARTS] = { ${_tp_bytes}};
")
    set(LZMA_DIR ${H2_ROOT}/third_party/lzma)
    add_library(main SHARED ${H2_SERVER_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/app_android.c ${CMAKE_CURRENT_SOURCE_DIR}/app_menu.c ${CMAKE_CURRENT_SOURCE_DIR}/app_touch.c
        ${H2_ROOT}/src/h2_gyro.c   # gyro aiming (issue #56)
        ${H2_ROOT}/src/h2_padmap.c # the player's own controller buttons
        ${H2_ROOT}/src/h2_borders.c # the picture in place of the black bars (issue #94)
        ${H2_COREMATH_OBJECTS}
        ${CMAKE_CURRENT_SOURCE_DIR}/app_texpack.c
        ${H2_ROOT}/src/h2_buttons.c ${H2_ROOT}/src/h2_button_layout.c   # button prompts (issue #53)
        ${LZMA_DIR}/7zArcIn.c ${LZMA_DIR}/7zBuf.c ${LZMA_DIR}/7zCrc.c ${LZMA_DIR}/7zCrcOpt.c ${LZMA_DIR}/7zDec.c
        ${LZMA_DIR}/7zStream.c ${LZMA_DIR}/7zAlloc.c ${LZMA_DIR}/7zFile.c ${LZMA_DIR}/LzmaDec.c ${LZMA_DIR}/Lzma2Dec.c
        ${LZMA_DIR}/CpuArch.c ${LZMA_DIR}/Bcj2.c ${LZMA_DIR}/Bra.c ${LZMA_DIR}/Bra86.c ${LZMA_DIR}/BraIA64.c ${LZMA_DIR}/Delta.c
        $<TARGET_OBJECTS:h2_gen> $<TARGET_OBJECTS:h2_vk> $<TARGET_OBJECTS:h2_vk_hlsl>)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/app_texpack.c PROPERTIES
        INCLUDE_DIRECTORIES "${LZMA_DIR};${CMAKE_BINARY_DIR}/generated")
    h2_embed(main ${H2_ROOT})
    target_include_directories(main BEFORE PRIVATE ${H2_SERVER}/compat)
    target_include_directories(main PRIVATE ${H2_ROOT}/src ${H2_RECOMP_DIR} ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src
        ${XBOXRECOMP_DIR}/src/kernel ${H2_SERVER} ${H2_OPENSSL}/include ${H2_SDL2}/include/SDL2)
    target_compile_definitions(main PRIVATE H2_LINUX_SERVER=1 H2_ANDROID=1 H2_VULKAN=1 H2_APP=1)
    target_compile_options(main PRIVATE -Wno-deprecated-declarations -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-pointer-sign)
    target_link_libraries(main PRIVATE xboxrecomp OpenSSL::Crypto ${H2_SDL2}/lib/libSDL2.a
        ${H2_SHADERC}/obj/local/arm64-v8a/libshaderc_combined.a vulkan android log m dl GLESv2 EGL OpenSLES c++_static c++abi)
    target_link_options(main PRIVATE -Wl,--no-dependent-libraries -Wl,--no-undefined)
    # libdownloader.so: the disc's Downloader.xbe (Content Download), the Windows halo2_downloader.exe's twin
    # (../linux-game/CMakeLists.txt): its own generated code with the game's window, renderer and pads, loaded by
    # DownloadActivity in a process of its own. Not built when a tree has no src/downloader/gen.
    set(H2_DOWNLOADER_DIR "${H2_RECOMP_DIR}/../downloader" CACHE PATH "src/downloader of a work tree (generated code)")
    file(GLOB H2_DL_GEN CONFIGURE_DEPENDS "${H2_DOWNLOADER_DIR}/gen/*.c")
    if(H2_DL_GEN)
        add_library(h2_dl_gen OBJECT ${H2_DL_GEN})
        target_include_directories(h2_dl_gen PRIVATE ${H2_ROOT}/src ${H2_DOWNLOADER_DIR} ${H2_DOWNLOADER_DIR}/gen
            ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
        # the game's recomp_types.h first (same guard): one version of the lifter's helpers for both libraries
        target_compile_options(h2_dl_gen PRIVATE -w -include stdint.h "SHELL:-include ${H2_COREMATH_HEADER}"
            "SHELL:-include ${H2_RECOMP_DIR}/gen/recomp_types.h")
        set_source_files_properties(${H2_DOWNLOADER_DIR}/gen/recomp_dispatch.c PROPERTIES COMPILE_OPTIONS "-URECOMP_GENERATED_CODE")
        target_compile_definitions(h2_dl_gen PRIVATE RECOMP_GENERATED_CODE)     # before the header above, not after it
        get_target_property(_dl main SOURCES)
        list(FILTER _dl EXCLUDE REGEX "/(recomp_manual|h2_switch_cases|h2_account|h2_coop|h2_coop_net|h2_bot|h2_bot_p[234]|h2_server|h2_taps|h2_pace)\\.c$")
        list(FILTER _dl EXCLUDE REGEX "TARGET_OBJECTS:h2_gen>")
        add_library(downloader SHARED ${_dl} ${H2_ROOT}/src/downloader/manual.c ${H2_ROOT}/linux-game/downloader_stubs.c
            $<TARGET_OBJECTS:h2_dl_gen>)
        h2_embed(downloader ${H2_ROOT})
        foreach(p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS)
            get_target_property(_v main ${p})
            if(NOT _v STREQUAL "_v-NOTFOUND")
                set_property(TARGET downloader PROPERTY ${p} "${_v}")
            endif()
        endforeach()
        target_compile_definitions(downloader PRIVATE H2_DOWNLOADER=1)
    else()
        message(STATUS "no ${H2_DOWNLOADER_DIR}/gen: libdownloader.so (Content Download) is not built")
    endif()
    # libh2setup.so: the first-run setup (SetupActivity.java, app_setup.c) runs the PC importers in-process: the game
    # files from the player's disc image, the Map Pack's maps from its disc (installer/, on installer/posix)
    add_library(h2setup SHARED ${CMAKE_CURRENT_SOURCE_DIR}/app_setup.c ${H2_ROOT}/installer/halo2_import.c
        ${H2_ROOT}/installer/halo2_mappack.c ${H2_ROOT}/installer/halo2_voices.c ${H2_ROOT}/installer/posix/posix.c
        ${H2_ROOT}/installer/halo2_vista.cpp)
    # Uplift and District must come out byte for byte as on the PC: no fused multiply-add, char signed as there
    set_source_files_properties(${H2_ROOT}/installer/halo2_vista.cpp PROPERTIES COMPILE_DEFINITIONS "H2_VISTA_LIB=1"
        COMPILE_OPTIONS "-std=c++17;-O2;-fexceptions;-frtti;-ffp-contract=off;-fsigned-char")
    set_source_files_properties(${H2_ROOT}/installer/halo2_voices.c PROPERTIES COMPILE_DEFINITIONS "wmain=h2_voices_wmain")
    set_source_files_properties(${H2_ROOT}/installer/halo2_import.c PROPERTIES COMPILE_DEFINITIONS "wmain=h2_import_wmain")
    set_source_files_properties(${H2_ROOT}/installer/halo2_mappack.c PROPERTIES COMPILE_DEFINITIONS "wmain=h2_mappack_wmain")
    target_include_directories(h2setup BEFORE PRIVATE ${H2_ROOT}/installer/posix ${H2_ROOT}/installer ${H2_OPENSSL}/include)
    target_compile_definitions(h2setup PRIVATE H2_POSIX_NO_MAIN=1)
    target_compile_options(h2setup PRIVATE -Wall -Wno-unused-function -Wno-deprecated-declarations)
    target_link_libraries(h2setup PRIVATE OpenSSL::Crypto log c++_static c++abi)
    target_link_options(h2setup PRIVATE -Wl,--no-undefined)
    if(H2_PGO STREQUAL "record")
        target_sources(main PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/pgo_record.c)
    endif()
    # H2_CALLPROF (test, off): count getenv/memcmp/memcpy calls by caller (callprof.c), printed every 10 s
    option(H2_CALLPROF "test: count getenv/memcmp/memcpy calls by caller" OFF)
    if(H2_CALLPROF)
        target_sources(main PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/callprof.c)
        target_link_options(main PRIVATE -Wl,--wrap=getenv -Wl,--wrap=memcmp -Wl,--wrap=memcpy)
    endif()
endif()
# the Windows sources' #pragma comment(lib, "ws2_32.lib") etc.: lld honours them on ELF unless told not to
target_link_options(h2server PRIVATE -Wl,--no-dependent-libraries)
