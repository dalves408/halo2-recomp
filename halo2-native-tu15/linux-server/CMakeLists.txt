# The Linux dedicated server (h2server): the game with no window, no graphics and no sound, run as a System Link
# host with the web page and a terminal console. Linux only; the Windows game keeps ../CMakeLists.txt.
#
#   cmake -S linux-server -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build build-linux
cmake_minimum_required(VERSION 3.20)
project(h2server C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# System Link runs one simulation on every machine: a multiply-add fused into one FMA rounds differently from the
# PC builds and splits the game. GCC and clang fuse by default on ARM64 (Raspberry Pi); x86 builds have no FMA
# without -march, so this changes nothing there.
string(APPEND CMAKE_C_FLAGS " -ffp-contract=off")
string(APPEND CMAKE_CXX_FLAGS " -ffp-contract=off")
# frame pointers kept everywhere: H2_PROF_STACKS (prof_linux.c) walks them for call stacks; a few percent at most
string(APPEND CMAKE_C_FLAGS " -fno-omit-frame-pointer")
string(APPEND CMAKE_CXX_FLAGS " -fno-omit-frame-pointer")
if(WIN32)
    message(FATAL_ERROR "linux-server is the Linux build; Windows uses the main CMakeLists.txt")
endif()

set(H2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(XBOXRECOMP_DIR "${H2_ROOT}/../xboxrecomp-toolkit" CACHE PATH "Path to the xboxrecomp toolkit root directory")
set(XBOXRECOMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
# H2_HEADLESS_SDL2: the prefix of a static SDL2 built with only its dummy video/audio drivers (no X11, Wayland,
# PulseAudio...: see linux-server/headless/build_sdl2.sh). The server then needs only libc, libm and libcrypto: the
# Raspberry Pi / ARM64 build and any machine with no desktop. The toolkit's OpenGL D3D8 layer is left out (as on
# Android); the server never draws.
set(H2_HEADLESS_SDL2 "" CACHE PATH "static headless SDL2 prefix (no desktop libraries)")
if(H2_HEADLESS_SDL2)
    set(SDL2_DIR ${H2_HEADLESS_SDL2}/lib/cmake/SDL2 CACHE PATH "" FORCE)
    list(APPEND CMAKE_FIND_ROOT_PATH ${H2_HEADLESS_SDL2})
    list(APPEND CMAKE_PREFIX_PATH ${H2_HEADLESS_SDL2})
    set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "" FORCE)
    include_directories(${XBOXRECOMP_DIR}/src/d3d)
endif()
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB H2_GEN_SOURCES CONFIGURE_DEPENDS "${H2_ROOT}/src/recomp/gen/*.c")
# H2_GEN_OVERRIDE_DIR: a generated file there (same name) replaces src/recomp/gen's copy (traces; android branch)
set(H2_GEN_OVERRIDE_DIR "" CACHE PATH "folder of edited generated files")
if(H2_GEN_OVERRIDE_DIR)
  file(GLOB _h2_over "${H2_GEN_OVERRIDE_DIR}/*.c")
  foreach(_f ${_h2_over})
    get_filename_component(_n ${_f} NAME)
    list(REMOVE_ITEM H2_GEN_SOURCES "${H2_ROOT}/src/recomp/gen/${_n}")
    list(APPEND H2_GEN_SOURCES ${_f})
  endforeach()
endif()
add_library(h2_gen OBJECT ${H2_GEN_SOURCES})
target_include_directories(h2_gen PRIVATE ${H2_ROOT}/src ${H2_ROOT}/src/recomp ${H2_ROOT}/src/recomp/gen ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
target_compile_options(h2_gen PRIVATE -w -include stdint.h)
# the same sin, cos, atan2... bits on every system (src/coremath/README.md)
include(${H2_ROOT}/src/coremath/coremath.cmake)
target_compile_options(h2_gen PRIVATE "SHELL:-include ${H2_COREMATH_HEADER}")
set_property(SOURCE ${H2_ROOT}/src/h2_coop.c APPEND PROPERTY COMPILE_DEFINITIONS H2_COREMATH=1)

set(H2_SERVER_SOURCES
    ${H2_ROOT}/src/recomp_manual.c
    ${H2_ROOT}/src/h2_switch_cases.c
    ${H2_ROOT}/src/h2_pace.c
    ${H2_ROOT}/src/h2_aim_assist.c
    ${H2_ROOT}/src/h2_checkpoint.c
    ${H2_ROOT}/src/h2_coop.c
    ${H2_ROOT}/src/h2_coop_net.c
    ${H2_ROOT}/src/h2_diag.c
    ${H2_ROOT}/src/h2_server.c
    ${H2_ROOT}/src/h2_bot.c
    ${H2_ROOT}/src/h2_bot_p2.c
    ${H2_ROOT}/src/h2_bot_p3.c
    ${H2_ROOT}/src/h2_bot_p4.c
    ${H2_ROOT}/src/h2_interp.c
    ${H2_ROOT}/src/h2_account.c
    ${H2_ROOT}/src/h2_content.c
    ${H2_ROOT}/src/h2_maps.c
    ${H2_ROOT}/src/h2_release.c
    ${CMAKE_CURRENT_SOURCE_DIR}/compat/win_shim.c
    ${CMAKE_CURRENT_SOURCE_DIR}/server_stubs.c
    ${H2_ROOT}/src/gpu/vsh_hlsl.c
    ${H2_ROOT}/src/gpu/rc_hlsl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/server_main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/tray_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/disc_setup.c
    ${CMAKE_CURRENT_SOURCE_DIR}/prof_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/firewall_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/lcd_hat.c
)
# The Pi LCD HAT's hardware and hub: the lcdserverhub repo (github.com/dalves408/lcdserverhub), kept here by git
# subtree in lcdserverhub/ (shared with the MvC2 room server; change it there, then git subtree pull). It adds the
# lcd-hub target: the hub on its own, which install-service.sh --lcd puts in /usr/local/bin (h2server --lcd-hub is
# the same program, for a build without it).
include(${CMAKE_CURRENT_SOURCE_DIR}/lcdserverhub/lcdserverhub.cmake)
list(APPEND H2_SERVER_SOURCES ${LCDSERVERHUB_SOURCES})
add_executable(h2server ${H2_SERVER_SOURCES} ${H2_COREMATH_OBJECTS} $<TARGET_OBJECTS:h2_gen>)
set_source_files_properties(${H2_ROOT}/src/h2_maps.c PROPERTIES COMPILE_DEFINITIONS "H2_MAPS_NO_TR=1")   # no menus, no h2_lang.c
target_include_directories(h2server BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/compat)
target_include_directories(h2server PRIVATE ${H2_ROOT}/src ${H2_ROOT}/src/recomp ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR} ${LCDSERVERHUB_DIR})
target_compile_definitions(h2server PRIVATE H2_LINUX_SERVER=1)
target_compile_options(h2server PRIVATE -Wno-deprecated-declarations -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-pointer-sign)
find_package(OpenSSL REQUIRED)
target_link_libraries(h2server PRIVATE xboxrecomp OpenSSL::Crypto m pthread dl)

# the server's web page and profile template, built in (h2_server.c writes them back when they are missing)
set(H2_EMBED_DIR ${CMAKE_BINARY_DIR}/embed)
add_custom_command(OUTPUT ${H2_EMBED_DIR}/h2_embed_webui.h
    COMMAND ${CMAKE_COMMAND} -DIN=${H2_ROOT}/src/webui/index.html -DOUT=${H2_EMBED_DIR}/h2_embed_webui.h -DNAME=h2_embed_webui
            -P ${H2_ROOT}/cmake/embed_file.cmake
    DEPENDS ${H2_ROOT}/src/webui/index.html ${H2_ROOT}/cmake/embed_file.cmake)
add_custom_command(OUTPUT ${H2_EMBED_DIR}/h2_embed_profile.h
    COMMAND ${CMAKE_COMMAND} -DIN=${H2_ROOT}/linux-server/docker/profile-template/profile -DOUT=${H2_EMBED_DIR}/h2_embed_profile.h
            -DNAME=h2_embed_profile -P ${H2_ROOT}/cmake/embed_file.cmake
    DEPENDS ${H2_ROOT}/linux-server/docker/profile-template/profile ${H2_ROOT}/cmake/embed_file.cmake)
file(MAKE_DIRECTORY ${H2_EMBED_DIR})
target_sources(h2server PRIVATE ${H2_EMBED_DIR}/h2_embed_webui.h ${H2_EMBED_DIR}/h2_embed_profile.h)
target_include_directories(h2server PRIVATE ${H2_EMBED_DIR})

# H2_VULKAN: the PC renderer (src/gpu, unchanged) on Vulkan through a Direct3D 11 shim (src/gpu/vk), drawn when the
# server runs with H2_GPU=1. Needs Vulkan headers/loader and glslang (HLSL front end). The Android experiment.
option(H2_VULKAN "build the Vulkan renderer into h2server" OFF)
if(H2_VULKAN)
    enable_language(CXX)
    set(VK_DIR ${H2_ROOT}/src/gpu/vk)
    # the direct Vulkan renderer (vk_backend.c on vk_core); no D3D header anywhere (VKR_NO_D3D)
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/vk_backend.c
        COMMAND python3 ${VK_DIR}/port/assemble.py ${CMAKE_BINARY_DIR}/vk_backend.c
        DEPENDS ${VK_DIR}/port/part1.c ${VK_DIR}/port/part2.c ${VK_DIR}/port/part3.c ${VK_DIR}/port/part4.c
                ${VK_DIR}/port/part5.c ${VK_DIR}/port/part6.c ${VK_DIR}/port/assemble.py)
    add_library(h2_vk OBJECT ${CMAKE_BINARY_DIR}/vk_backend.c ${VK_DIR}/vk_core.c ${VK_DIR}/vk_output.c
        ${VK_DIR}/vk_helpers.c ${VK_DIR}/vk_bc.c ${VK_DIR}/vk_win.c ${VK_DIR}/vk_stubs.c ${VK_DIR}/vk_tex_pack.c ${VK_DIR}/vk_etc.c
        ${H2_ROOT}/src/gpu/render_scale.c ${H2_ROOT}/src/gpu/texture_decode.c ${H2_ROOT}/src/gpu/shader_cache.c
        ${H2_ROOT}/src/perf_counters.c)
    target_include_directories(h2_vk BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/compat)
    target_include_directories(h2_vk PRIVATE ${VK_DIR} ${H2_ROOT}/src ${H2_ROOT}/src/gpu ${H2_ROOT}/src/recomp
        ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel ${XBOXRECOMP_DIR}/src/d3d
        ${XBOXRECOMP_DIR}/src/video)
    target_compile_definitions(h2_vk PRIVATE H2_LINUX_SERVER=1 H2_VULKAN=1 VKR_NO_D3D=1 VKD_BACKEND_TU=1)
    target_compile_options(h2_vk PRIVATE -w -include ${VK_DIR}/include/vk_prelude.h)
    # the shader generators' Vulkan-only guards (window-clip loop cap, vertex position guard)
    set_source_files_properties(${H2_ROOT}/src/gpu/vsh_hlsl.c ${H2_ROOT}/src/gpu/rc_hlsl.c PROPERTIES COMPILE_DEFINITIONS VKR_NO_D3D=1)
    add_library(h2_vk_hlsl OBJECT ${VK_DIR}/vk_hlsl.cpp)
    target_compile_definitions(h2_vk_hlsl PRIVATE ENABLE_HLSL=1 ENABLE_OPT=1)
    target_include_directories(h2_vk_hlsl PRIVATE ${VK_DIR} ${GLSLANG_INCLUDE_DIR})
    target_sources(h2server PRIVATE $<TARGET_OBJECTS:h2_vk> $<TARGET_OBJECTS:h2_vk_hlsl>)
    target_compile_definitions(h2server PRIVATE H2_VULKAN=1)
    set_target_properties(h2server PROPERTIES LINKER_LANGUAGE CXX)
    target_link_libraries(h2server PRIVATE ${H2_GLSLANG_LIBS} vulkan)
endif()

# halo2_import and halo2_mappack: the Windows importers (../installer) built on Linux with installer/posix, so the
# server can set itself up from the player's disc images (server_main.c: disc_setup). The title update patches go
# beside them in patches/ (installer/patches/*.tu15.h2p).
foreach(tool halo2_import halo2_mappack)
    add_executable(${tool} ${H2_ROOT}/installer/${tool}.c ${H2_ROOT}/installer/posix/posix.c)
    target_include_directories(${tool} BEFORE PRIVATE ${H2_ROOT}/installer/posix ${H2_ROOT}/installer)
    target_compile_options(${tool} PRIVATE -Wall -Wno-unused-function -Wno-deprecated-declarations)
    target_link_libraries(${tool} PRIVATE OpenSSL::Crypto)
endforeach()
# halo2_vista: builds Uplift and District from the player's Halo 2 for Windows Vista disc (../installer/halo2_vista.cpp,
# portable C++17, no libraries); disc_setup runs it like halo2_mappack.
enable_language(CXX)
add_executable(halo2_vista ${H2_ROOT}/installer/halo2_vista.cpp)
set_target_properties(halo2_vista PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_options(halo2_vista PRIVATE -Wall -Wno-unused-function)
target_link_options(halo2_vista PRIVATE -static-libstdc++)   # libgcc_s: on every system
file(GLOB H2_TU_PATCHES "${H2_ROOT}/installer/patches/*.tu15.h2p")
file(COPY ${H2_TU_PATCHES} DESTINATION ${CMAKE_BINARY_DIR}/patches)
