# The Linux desktop game (halo2): Steam Deck first, any x86-64 Linux with Vulkan. The game itself (linux-server's
# server_main.c built with H2_APP, as the Android app does), the Vulkan renderer (src/gpu/vk: the PC renderer ported
# to call Vulkan directly), SDL3 for the window, pads, sound and keys. No SDL2 anywhere in it (the toolkit is built
# with XBOXRECOMP_SDL3). The dedicated server keeps linux-server/CMakeLists.txt.
#
#   cmake -S linux-game -B build-game -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSDL3_DIR=<SDL3 build or prefix>
#   cmake --build build-game
#
# Needs: Vulkan headers + loader, glslang (static libs, with the HLSL front end) + SPIRV-Tools, SDL3, OpenSSL.
# src/recomp (the generated code) is made from the player's own XBE: H2_RECOMP_DIR names it when this tree has none.
cmake_minimum_required(VERSION 3.20)
project(halo2_linux C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
string(APPEND CMAKE_C_FLAGS " -ffp-contract=off")   # as linux-server: no fused multiply-add
string(APPEND CMAKE_CXX_FLAGS " -ffp-contract=off")
if(WIN32 OR ANDROID)
    message(FATAL_ERROR "linux-game is the Linux desktop build")
endif()

set(H2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(H2_SERVER "${H2_ROOT}/linux-server")
set(H2_RECOMP_DIR "${H2_ROOT}/src/recomp" CACHE PATH "src/recomp of a work tree (generated code)")
set(XBOXRECOMP_DIR "${H2_ROOT}/../xboxrecomp-toolkit" CACHE PATH "Path to the xboxrecomp toolkit root directory")
set(XBOXRECOMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(XBOXRECOMP_SDL3 ON CACHE BOOL "" FORCE)            # the toolkit's audio and keyboard on SDL3
set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "" FORCE)     # no OpenGL D3D8 layer: the Vulkan renderer draws
set(H2_GLSLANG_LIBS "glslang;SPIRV;glslang-default-resource-limits;MachineIndependent;GenericCodeGen;OSDependent;SPIRV-Tools-opt;SPIRV-Tools"
    CACHE STRING "glslang + SPIRV-Tools libraries (static), in link order")
set(GLSLANG_INCLUDE_DIR "/usr/include/glslang" CACHE PATH "glslang headers")
find_package(SDL3 REQUIRED CONFIG)
find_package(OpenSSL REQUIRED)
include_directories(${XBOXRECOMP_DIR}/src/d3d)     # xboxrecomp.h includes d3d8_xbox.h even with the D3D8 layer off
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# Pads: every pad through SDL3 (the Windows player's override, overrides/xinput_device.c + sdl3_pad.inc: the same
# port rules and the controller kind the button prompts follow), with no XInput (linux-game/compat/xinput.h).
get_target_property(_h2_input_sources xbox_input SOURCES)
list(FILTER _h2_input_sources EXCLUDE REGEX "xinput_device\\.c$")
set_property(TARGET xbox_input PROPERTY SOURCES "${_h2_input_sources}")
target_sources(xbox_input PRIVATE ${H2_ROOT}/overrides/xinput_device.c ${CMAKE_CURRENT_SOURCE_DIR}/pad_stubs.c)
target_include_directories(xbox_input BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/compat ${H2_SERVER}/compat)
target_include_directories(xbox_input PRIVATE ${H2_ROOT}/overrides ${XBOXRECOMP_DIR}/src/input)
target_compile_definitions(xbox_input PRIVATE HALO2_SDL3=1 H2_LINUX_SERVER=1 H2_LINUX_GAME=1)
target_compile_options(xbox_input PRIVATE -Wno-unknown-pragmas -Wno-unused-parameter -Wno-sign-compare)
target_link_libraries(xbox_input PUBLIC SDL3::SDL3)

# the generated code
file(GLOB H2_GEN_SOURCES CONFIGURE_DEPENDS "${H2_RECOMP_DIR}/gen/*.c")
add_library(h2_gen OBJECT ${H2_GEN_SOURCES})
target_include_directories(h2_gen PRIVATE ${H2_ROOT}/src ${H2_RECOMP_DIR} ${H2_RECOMP_DIR}/gen ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
target_compile_options(h2_gen PRIVATE -w -include stdint.h)
# the same sin, cos, atan2... bits on every system (src/coremath/README.md)
include(${H2_ROOT}/src/coremath/coremath.cmake)
target_compile_options(h2_gen PRIVATE "SHELL:-include ${H2_COREMATH_HEADER}")
set_property(SOURCE ${H2_ROOT}/src/h2_coop.c APPEND PROPERTY COMPILE_DEFINITIONS H2_COREMATH=1)

# the Vulkan renderer (as linux-server's H2_VULKAN and android/)
set(VK_DIR ${H2_ROOT}/src/gpu/vk)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/vk_backend.c
    COMMAND python3 ${VK_DIR}/port/assemble.py ${CMAKE_BINARY_DIR}/vk_backend.c
    DEPENDS ${VK_DIR}/port/part1.c ${VK_DIR}/port/part2.c ${VK_DIR}/port/part3.c ${VK_DIR}/port/part4.c
            ${VK_DIR}/port/part5.c ${VK_DIR}/port/part6.c ${VK_DIR}/port/assemble.py)
add_library(h2_vk OBJECT ${CMAKE_BINARY_DIR}/vk_backend.c ${VK_DIR}/vk_core.c ${VK_DIR}/vk_output.c
    ${VK_DIR}/vk_helpers.c ${VK_DIR}/vk_smaa.c ${VK_DIR}/vk_bc.c ${VK_DIR}/vk_win.c ${VK_DIR}/vk_stubs.c ${VK_DIR}/vk_tex_pack.c ${VK_DIR}/vk_etc.c
    ${H2_ROOT}/src/gpu/render_scale.c ${H2_ROOT}/src/gpu/texture_decode.c ${H2_ROOT}/src/gpu/shader_cache.c
    ${H2_ROOT}/src/perf_counters.c)
target_include_directories(h2_vk BEFORE PRIVATE ${H2_SERVER}/compat)
target_include_directories(h2_vk PRIVATE ${VK_DIR} ${H2_ROOT}/src ${H2_ROOT}/src/gpu ${H2_RECOMP_DIR}
    ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel ${XBOXRECOMP_DIR}/src/d3d
    ${XBOXRECOMP_DIR}/src/video)
target_compile_definitions(h2_vk PRIVATE _GNU_SOURCE=1 H2_LINUX_SERVER=1 H2_LINUX_GAME=1 H2_VULKAN=1 VKR_NO_D3D=1 VKD_BACKEND_TU=1)
target_compile_options(h2_vk PRIVATE -w -include ${VK_DIR}/include/vk_prelude.h)
set_source_files_properties(${H2_ROOT}/src/gpu/vsh_hlsl.c ${H2_ROOT}/src/gpu/rc_hlsl.c PROPERTIES COMPILE_DEFINITIONS VKR_NO_D3D=1)
add_library(h2_vk_hlsl OBJECT ${VK_DIR}/vk_hlsl.cpp)
# H2_SHADERC_SRC: glslang from a shaderc source tree (the NDK's), built for this host -- the AppImage build in the
# Ubuntu 22.04 chroot, whose own glslang (11.8) is too old. H2_SHADERC_GEN: that build's generated include folder
# (glslang/build_info.h). Else the system's glslang (GLSLANG_INCLUDE_DIR, H2_GLSLANG_LIBS).
set(H2_SHADERC_SRC "" CACHE PATH "shaderc source tree (glslang, SPIRV-Tools, libshaderc_util) built for this host")
set(H2_SHADERC_GEN "" CACHE PATH "its generated include folder (glslang/build_info.h)")
if(H2_SHADERC_SRC)
    target_compile_definitions(h2_vk_hlsl PRIVATE ENABLE_HLSL=1 ENABLE_OPT=1 VKD_SHADERC=1)
    target_include_directories(h2_vk_hlsl PRIVATE ${VK_DIR} ${H2_SHADERC_SRC}/third_party/glslang
        ${H2_SHADERC_SRC}/libshaderc_util/include ${H2_SHADERC_SRC}/third_party/spirv-tools/include ${H2_SHADERC_GEN})
else()
    target_compile_definitions(h2_vk_hlsl PRIVATE ENABLE_HLSL=1 ENABLE_OPT=1)
    target_include_directories(h2_vk_hlsl PRIVATE ${VK_DIR} ${GLSLANG_INCLUDE_DIR})
endif()

set(H2_GAME_SOURCES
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
    ${H2_ROOT}/src/h2_buttons.c
    ${H2_ROOT}/src/h2_button_layout.c
    ${H2_ROOT}/src/h2_draw_distance.c
    ${H2_ROOT}/src/h2_lang.c
    ${H2_ROOT}/src/h2_voices.c
    ${H2_ROOT}/src/h2_audio.c
    ${H2_ROOT}/src/gpu/vsh_hlsl.c
    ${H2_ROOT}/src/gpu/rc_hlsl.c
    ${H2_SERVER}/compat/win_shim.c
    ${H2_SERVER}/server_stubs.c
    ${H2_SERVER}/server_main.c
    ${H2_SERVER}/tray_linux.c
    ${H2_SERVER}/disc_setup.c
    ${H2_SERVER}/firewall_linux.c
    ${H2_SERVER}/prof_linux.c
    ${H2_ROOT}/android/app_menu.c
    ${CMAKE_CURRENT_SOURCE_DIR}/app_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/linux_menu.c
    ${CMAKE_CURRENT_SOURCE_DIR}/texture_job_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/update_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/linux_mouse.c
    ${H2_ROOT}/src/h2_gyro.c
    ${H2_ROOT}/src/keybinds.c
    ${H2_ROOT}/src/h2_keys.c
    ${H2_ROOT}/src/h2_padmap.c
    ${H2_ROOT}/src/h2_borders.c
    ${CMAKE_CURRENT_SOURCE_DIR}/game_stubs.c
)
add_executable(halo2 ${H2_GAME_SOURCES} ${H2_COREMATH_OBJECTS} $<TARGET_OBJECTS:h2_gen> $<TARGET_OBJECTS:h2_vk> $<TARGET_OBJECTS:h2_vk_hlsl>)
include(${H2_ROOT}/cmake/h2_embed.cmake)
h2_embed(halo2 ${H2_ROOT})
target_include_directories(halo2 BEFORE PRIVATE ${H2_SERVER}/compat)
target_include_directories(halo2 PRIVATE ${H2_ROOT}/src ${H2_RECOMP_DIR} ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src
    ${XBOXRECOMP_DIR}/src/kernel ${XBOXRECOMP_DIR}/src/input ${H2_SERVER})
target_compile_definitions(halo2 PRIVATE H2_LINUX_SERVER=1 H2_LINUX_GAME=1 H2_VULKAN=1 H2_APP=1)
# the player test build with the Delete-key bug capture (bugcapture_linux.c; the Windows build_capture.cmd): never a release
option(H2_BUGCAPTURE "Delete-key bug capture (a player test build)" OFF)
if(H2_BUGCAPTURE)
    target_sources(halo2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/bugcapture_linux.c)
    target_compile_definitions(halo2 PRIVATE H2_BUGCAPTURE=1)
    target_compile_definitions(h2_vk PRIVATE H2_BUGCAPTURE=1)
endif()
target_compile_options(halo2 PRIVATE -Wno-deprecated-declarations -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-pointer-sign)
set_target_properties(halo2 PROPERTIES LINKER_LANGUAGE CXX
    BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib;$ORIGIN")   # libSDL3.so.0 ships beside it
target_link_libraries(halo2 PRIVATE xboxrecomp SDL3::SDL3 OpenSSL::Crypto ${H2_GLSLANG_LIBS} vulkan m pthread dl)
get_filename_component(H2_CLANG_REAL "${CMAKE_C_COMPILER}" REALPATH)
get_filename_component(H2_CLANG_DIR "${H2_CLANG_REAL}" DIRECTORY)
find_program(H2_LLD NAMES ld.lld ld.lld-15 HINTS "${H2_CLANG_DIR}")   # Ubuntu keeps it beside clang, not on the path
if(H2_LLD)      # lld also honours the Windows sources' #pragma comment(lib, ...) unless told not to
    target_link_options(halo2 PRIVATE -fuse-ld=lld -Wl,--no-dependent-libraries)
endif()
# Whole-program optimisation for the renderer and the toolkit, as HALO2_PERF_LTO does on Windows (GitHub issue #67).
# The generated code stays out of it (link time).
option(H2_LTO "ThinLTO for the Vulkan renderer and the toolkit libraries (clang + lld)" ON)
if(H2_LTO AND H2_LLD AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    foreach(t h2_vk xbox_kernel xbox_nv2a xbox_apu xbox_dsound xbox_video xbox_usb xbox_input)
        if(TARGET ${t})
            target_compile_options(${t} PRIVATE -flto=thin)
        endif()
    endforeach()
    target_link_options(halo2 PRIVATE -flto=thin -Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/thinlto)
endif()

# halo2_downloader: the disc's Downloader.xbe (Main menu > Content Download), the Windows halo2_downloader.exe's twin
# (../CMakeLists.txt): its own generated code (src/downloader/gen), the game's window, renderer, pads and settings,
# without the game's own hooks, bots, co-op and account code. app_linux.c goes from one program to the other.
set(H2_DOWNLOADER_DIR "${H2_RECOMP_DIR}/../downloader" CACHE PATH "src/downloader of a work tree (generated code)")
file(GLOB H2_DL_GEN CONFIGURE_DEPENDS "${H2_DOWNLOADER_DIR}/gen/*.c")
if(H2_DL_GEN)
    add_library(h2_dl_gen OBJECT ${H2_DL_GEN})
    target_include_directories(h2_dl_gen PRIVATE ${H2_ROOT}/src ${H2_DOWNLOADER_DIR} ${H2_DOWNLOADER_DIR}/gen
        ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
    # the game's recomp_types.h first (same guard): one version of the lifter's helpers for both programs
    target_compile_options(h2_dl_gen PRIVATE -w -include stdint.h "SHELL:-include ${H2_COREMATH_HEADER}"
        "SHELL:-include ${H2_RECOMP_DIR}/gen/recomp_types.h")
    set_source_files_properties(${H2_DOWNLOADER_DIR}/gen/recomp_dispatch.c PROPERTIES COMPILE_OPTIONS "-URECOMP_GENERATED_CODE")
    target_compile_definitions(h2_dl_gen PRIVATE RECOMP_GENERATED_CODE)     # before the header above, not after it
    set(H2_DL_SOURCES ${H2_GAME_SOURCES})
    list(FILTER H2_DL_SOURCES EXCLUDE REGEX "/(recomp_manual|h2_switch_cases|h2_account|h2_coop|h2_coop_net|h2_bot|h2_bot_p[234]|h2_server|h2_taps|h2_pace)\\.c$")
    add_executable(halo2_downloader ${H2_DL_SOURCES} ${H2_ROOT}/src/downloader/manual.c ${CMAKE_CURRENT_SOURCE_DIR}/downloader_stubs.c
        ${H2_COREMATH_OBJECTS} $<TARGET_OBJECTS:h2_dl_gen> $<TARGET_OBJECTS:h2_vk> $<TARGET_OBJECTS:h2_vk_hlsl>)
    h2_embed(halo2_downloader ${H2_ROOT})
    foreach(p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS LINKER_LANGUAGE
              BUILD_WITH_INSTALL_RPATH INSTALL_RPATH)
        get_target_property(_v halo2 ${p})
        if(NOT _v STREQUAL "_v-NOTFOUND")
            set_property(TARGET halo2_downloader PROPERTY ${p} "${_v}")
        endif()
    endforeach()
    target_compile_definitions(halo2_downloader PRIVATE H2_DOWNLOADER=1)
else()
    message(STATUS "no ${H2_DOWNLOADER_DIR}/gen: halo2_downloader (Content Download) is not built")
endif()

# the disc importers (as linux-server): the game sets itself up from the player's disc images (disc_setup.c)
add_executable(h2_console_link console_link.c)   # real Xbox consoles on the LAN (nvnet_link.c starts it)
foreach(tool halo2_import halo2_mappack halo2_voices)
    add_executable(${tool} ${H2_ROOT}/installer/${tool}.c ${H2_ROOT}/installer/posix/posix.c)
    target_include_directories(${tool} BEFORE PRIVATE ${H2_ROOT}/installer/posix ${H2_ROOT}/installer)
    target_compile_options(${tool} PRIVATE -Wno-deprecated-declarations)
    target_link_libraries(${tool} PRIVATE OpenSSL::Crypto)
endforeach()
# halo2_vista: Uplift and District from the player's Halo 2 for Windows Vista disc (../installer/halo2_vista.cpp, C++17)
enable_language(CXX)
add_executable(halo2_vista ${H2_ROOT}/installer/halo2_vista.cpp)
set_target_properties(halo2_vista PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_link_options(halo2_vista PRIVATE -static-libstdc++)   # libgcc_s: on every system
# halo2_videos: the Map Pack's bonus videos for the settings app (list, play, re-encode with the player's ffmpeg); the
# decoder is config.exe's (native/config/media.c), its file calls the importers' (installer/posix)
add_executable(halo2_videos halo2_videos.c ${H2_ROOT}/native/config/media.c ${H2_ROOT}/installer/posix/posix.c)
target_include_directories(halo2_videos BEFORE PRIVATE ${H2_ROOT}/installer/posix)
target_include_directories(halo2_videos PRIVATE ${H2_ROOT}/native/config ${H2_ROOT}/src)
target_compile_definitions(halo2_videos PRIVATE H2_POSIX_NO_MAIN=1 _FILE_OFFSET_BITS=64)
target_compile_options(halo2_videos PRIVATE -Wno-deprecated-declarations)
target_link_libraries(halo2_videos PRIVATE SDL3::SDL3 OpenSSL::Crypto m dl)
# halo2_delta: an update starts from the parts of the old AppImage that did not change (appimage/setup.py)
add_executable(halo2_delta delta_cli.c)
target_compile_definitions(halo2_delta PRIVATE _FILE_OFFSET_BITS=64)
# the hi-res texture pack's unpacker for Setup (texture_unpack_cli.c, the Windows helper's decoder; LZMA SDK)
set(H2_LZMA ${H2_ROOT}/third_party/lzma)
add_executable(halo2_texunpack texture_unpack_cli.c ${H2_LZMA}/7zArcIn.c ${H2_LZMA}/7zBuf.c ${H2_LZMA}/7zCrc.c
    ${H2_LZMA}/7zCrcOpt.c ${H2_LZMA}/7zDec.c ${H2_LZMA}/7zStream.c ${H2_LZMA}/7zAlloc.c ${H2_LZMA}/7zFile.c
    ${H2_LZMA}/LzmaDec.c ${H2_LZMA}/Lzma2Dec.c ${H2_LZMA}/CpuArch.c ${H2_LZMA}/Bcj2.c ${H2_LZMA}/Bra.c
    ${H2_LZMA}/Bra86.c ${H2_LZMA}/BraIA64.c ${H2_LZMA}/Delta.c)
target_include_directories(halo2_texunpack PRIVATE ${H2_LZMA})
target_compile_definitions(halo2_texunpack PRIVATE Z7_NO_METHODS_FILTERS _FILE_OFFSET_BITS=64)
file(GLOB H2_TU_PATCHES "${H2_ROOT}/installer/patches/*.tu15.h2p")
file(COPY ${H2_TU_PATCHES} DESTINATION ${CMAKE_BINARY_DIR}/patches)
