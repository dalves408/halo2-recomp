cmake_minimum_required(VERSION 3.20)

# ============================================================================
# YOUR_GAME_NAME - Static Recompilation
#
# Copy this template to your game project root and customize:
#   1. Change the project name below
#   2. Set XBOXRECOMP_DIR to where you cloned xboxrecomp
#   3. Adjust source file lists as you add game-specific code
#   4. Add any game-specific compile definitions or link libraries
# ============================================================================

project(halo2_recomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Player release build, in its own folder (scripts/build_installer.py):
#   cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DH2_RELEASE=ON
# The C runtime linked in (no VC++ redistributable to install), a .pdb kept for every exe (never shipped:
# scripts/symbolize_log.py reads a player's [CRASH]/[FREEZE] offsets with it), the Windows subsystem (no console
# window), and no developer switches (src/h2_release.c drops RECOMP_* from outside).
option(H2_RELEASE "Player release build" OFF)
if(H2_RELEASE)
    if(RECOMP_DEBUG_TOOLS)
        message(FATAL_ERROR "H2_RELEASE and RECOMP_DEBUG_TOOLS are separate builds")
    endif()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    add_compile_definitions(H2_RELEASE=1)
    string(APPEND CMAKE_C_FLAGS_RELEASE " /Zi")
    string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " /DEBUG /OPT:REF /OPT:ICF")
endif()

# Common definitions
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# ── xboxrecomp toolkit ──────────────────────────────────────────
#
# Option A: xboxrecomp as a subdirectory (simplest)
#   Place xboxrecomp/ next to your game project and use a relative path.
#
# Option B: find_package (if you install xboxrecomp system-wide)
#   find_package(xboxrecomp REQUIRED)
#
# Adjust this path to point to your xboxrecomp clone:
set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../xboxrecomp-toolkit" CACHE PATH
    "Path to the xboxrecomp toolkit root directory")

# Add xboxrecomp as a subdirectory -- this builds all 6 runtime libraries
# and provides the 'xboxrecomp' umbrella target to link against.
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# ── Recompiled game executable ──────────────────────────────────

# Collect generated recompiled code.
# The recomp pipeline outputs files into src/recomp/gen/.
# With --split 1000, you get gen_0000.c, gen_0001.c, etc.
# CONFIGURE_DEPENDS so re-running the recompiler picks up added/removed files
# without a manual re-configure. A plain GLOB is evaluated once at configure
# time, so a newly generated file (an extra chunk, recomp_stubs_unresolved.c)
# is silently left out of the build and shows up as unresolved externals.
file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")

# Core game sources
# Diagnostic helpers such as the DEL screenshot hotkey. Default OFF so a
# release configure does not compile them in. This test package is built with
# -DRECOMP_DEBUG_TOOLS=ON; keep the option off for any release build.
option(RECOMP_DEBUG_TOOLS "Compile in diagnostic helpers such as the DEL screenshot hotkey" OFF)

set(GAME_SOURCES
    src/main.c
    src/recomp_manual.c
    src/h2_switch_cases.c
    src/h2_account.c
    src/h2_frame.c
    src/h2_mouse.c
    src/h2_aim_assist.c
    src/h2_gyro.c
    src/h2_keys.c
    src/h2_padmap.c
    src/h2_borders.c
    src/h2_interp.c
    src/h2_taps.c
    src/h2_pace.c
    src/h2_checkpoint.c
    src/h2_buttons.c
    src/h2_button_layout.c
    src/h2_draw_distance.c
    src/h2_audio.c
    src/keybinds.c
    src/halo_ui.c
    src/h2_lang.c
    src/h2_voices.c
    src/update_check.c
    src/h2_release.c
    src/h2_saves.c
    src/h2_first_setup.c
    src/h2_diag.c
    src/h2_coop.c
    src/h2_coop_net.c
    src/h2_bot.c
    src/h2_bot_p2.c
    src/h2_bot_p3.c
    src/h2_bot_p4.c
    src/h2_content.c
    src/h2_maps.c
    src/h2_server.c
    src/gpu/d3d11_backend.c
    src/gpu/rc_hlsl.c
    src/gpu/render_scale.c
    src/gpu/shader_cache.c
    src/gpu/texture_decode.c
    src/gpu/texture_sampler.c
    src/gpu/tex_pack.c
    src/gpu/fxaa.c
    src/gpu/smaa.c
    src/gpu/player_shot.c
    src/gpu/vsh_hlsl.c
    src/settings.c
    src/overlay.c
    src/settings_ui.c
    installer/texture_job.c
    src/perf_counters.c
    src/perf_sampler.c
    # Add game-specific sources here, e.g.:
    # src/asset_loader.c
    # src/custom_renderer.c
)
if(RECOMP_DEBUG_TOOLS)
    list(APPEND GAME_SOURCES src/gpu/screenshot.c)
endif()
# A player test build for one bug report (GitHub issue #13, build_capture.cmd): Delete saves a capture of the
# moment -- what went on screen for 2.5 s, every render pass with the hi-res pack on and off, the draw log,
# GPU memory -- as one zip in data\captures. Never in a normal release.
option(H2_BUGCAPTURE "Delete-key bug capture (a player test build)" OFF)
if(H2_BUGCAPTURE)
    list(APPEND GAME_SOURCES src/gpu/bugcapture.c)
endif()

# The recomp pipeline also generates a dispatch header and function declarations.
# These are included by the generated .c files:
#   src/recomp/gen/recomp_funcs.h    - extern declarations for all recompiled functions
#   src/recomp/recomp_dispatch.h     - binary search dispatch table
#   src/recomp/recomp_types.h        - register model, ICALL macros, MEM helpers

add_executable(${PROJECT_NAME}
    ${GAME_SOURCES}
    ${RECOMP_GEN_SOURCES}
    res/halo2.rc
)
# the same sin, cos, atan2... bits as on Linux and Android (src/coremath/README.md)
include(${CMAKE_SOURCE_DIR}/src/coremath/coremath.cmake)
target_sources(${PROJECT_NAME} PRIVATE ${H2_COREMATH_OBJECTS})
if(H2_COREMATH_HEADER)
    set_property(SOURCE ${RECOMP_GEN_SOURCES} APPEND PROPERTY COMPILE_OPTIONS "/FI${H2_COREMATH_HEADER}")
    set_property(SOURCE src/h2_coop.c APPEND PROPERTY COMPILE_DEFINITIONS H2_COREMATH=1)
endif()

# Link against the xboxrecomp umbrella target (all 6 runtime libraries)
target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp winhttp)

# the server's web page and profile template, built in (h2_server.c writes them back when they are missing)
set(H2_EMBED_DIR ${CMAKE_BINARY_DIR}/embed)
add_custom_command(OUTPUT ${H2_EMBED_DIR}/h2_embed_webui.h
    COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/webui/index.html -DOUT=${H2_EMBED_DIR}/h2_embed_webui.h -DNAME=h2_embed_webui
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/webui/index.html ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake)
add_custom_command(OUTPUT ${H2_EMBED_DIR}/h2_embed_profile.h
    COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/linux-server/docker/profile-template/profile -DOUT=${H2_EMBED_DIR}/h2_embed_profile.h
            -DNAME=h2_embed_profile -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/linux-server/docker/profile-template/profile ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_file.cmake)
file(MAKE_DIRECTORY ${H2_EMBED_DIR})
target_sources(${PROJECT_NAME} PRIVATE ${H2_EMBED_DIR}/h2_embed_webui.h ${H2_EMBED_DIR}/h2_embed_profile.h)
target_include_directories(${PROJECT_NAME} PRIVATE ${H2_EMBED_DIR})
# The F1 menu's EXTRAS page (src/overlay.c): config.exe's page and video player, not in the downloader.
target_sources(${PROJECT_NAME} PRIVATE native/config/extras.c native/config/media.c)
target_link_libraries(${PROJECT_NAME} PRIVATE comdlg32 mfplat mfreadwrite mfuuid ole32)

# SDL3 controllers (Windows, 1.5 only): Xbox pads stay on XInput, every other
# pad (PlayStation, Switch, generic) comes from SDL3. The toolkit's
# xinput_device.c is left alone so a 1.0 build is unchanged.
set(HALO2_SDL3_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL3-3.4.20" CACHE PATH
    "SDL3 development package: include/SDL3, lib/x64/SDL3.lib, lib/x64/SDL3.dll")
option(HALO2_SDL3 "Windows: SDL3 for non-Xbox controllers beside XInput" ON)
if(HALO2_SDL3)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "HALO2_SDL3 is for the 64-bit Windows player build")
    endif()
    if(NOT EXISTS "${HALO2_SDL3_ROOT}/include/SDL3/SDL.h" OR NOT EXISTS "${HALO2_SDL3_ROOT}/lib/x64/SDL3.lib")
        message(FATAL_ERROR "HALO2_SDL3_ROOT must name an SDL3 development package (include/SDL3/SDL.h, lib/x64/SDL3.lib)")
    endif()
    get_target_property(_h2_input_sources xbox_input SOURCES)
    set(_h2_input_kept "")
    foreach(_s IN LISTS _h2_input_sources)
        if(NOT _s MATCHES "xinput_device\\.c$")
            list(APPEND _h2_input_kept "${_s}")
        endif()
    endforeach()
    set_property(TARGET xbox_input PROPERTY SOURCES "${_h2_input_kept}")
    target_sources(xbox_input PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/overrides/xinput_device.c")
    target_include_directories(xbox_input PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/overrides"
        "${HALO2_SDL3_ROOT}/include")
    target_link_libraries(xbox_input PUBLIC "${HALO2_SDL3_ROOT}/lib/x64/SDL3.lib")
    target_compile_definitions(xbox_input PRIVATE HALO2_SDL3=1)
    target_compile_definitions(${PROJECT_NAME} PRIVATE HALO2_SDL3=1)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${HALO2_SDL3_ROOT}/lib/x64/SDL3.dll"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>")
endif()


# Include paths for generated recomp headers
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/installer
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${XBOXRECOMP_DIR}/include
    ${XBOXRECOMP_DIR}/src
)

# Windows SDK libraries needed at link time
target_link_libraries(${PROJECT_NAME} PRIVATE
    d3d11
    d3dcompiler
    bcrypt
    dxgi
    dxguid
    $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>   # see src/input/CMakeLists.txt
    winmm
    shell32
    # Lets the fault handler resolve the host RIP back to the generated
    # function's symbol, i.e. to the guest function that faulted.
    dbghelp
)
target_link_libraries(${PROJECT_NAME} PRIVATE windowscodecs ole32)     # player_shot.c: PNG
if(RECOMP_DEBUG_TOOLS)
    target_compile_definitions(${PROJECT_NAME} PRIVATE RECOMP_DEBUG_TOOLS=1)
    target_link_libraries(${PROJECT_NAME} PRIVATE windowscodecs ole32)
endif()
if(H2_BUGCAPTURE)
    target_compile_definitions(${PROJECT_NAME} PRIVATE H2_BUGCAPTURE=1)
    target_link_libraries(${PROJECT_NAME} PRIVATE windowscodecs ole32 dxgi)
endif()

# MSVC-specific: large address aware, increase section limit for big generated files
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE
        /LARGEADDRESSAWARE
    )
    # The generated code files can be very large. Increase object file section limit.
    target_compile_options(${PROJECT_NAME} PRIVATE /bigobj /MP8)
endif()

# ── Game-specific additions ─────────────────────────────────────
#
# Add any game-specific libraries, loaders, or custom renderers below.
# Examples:
#
# # Custom texture loader for your game's format
# target_sources(${PROJECT_NAME} PRIVATE src/texture_loader.c)
#
# # If your game uses RenderWare, you may need a RW bridge layer
# target_sources(${PROJECT_NAME} PRIVATE src/rw_bridge.c)
#
# # Additional compile definitions for debugging
# target_compile_definitions(${PROJECT_NAME} PRIVATE
#     ENABLE_ICALL_TRACE=1
#     VERBOSE_KERNEL_LOG=1
# )

# -- PERF (analysis/perf): RelWithDebInfo defaults to /Ob1 (only explicit inline).
# Full inlining for the GPU back end and the toolkit's pushbuffer/kernel code.
# Configure with -DHALO2_PERF_OB2=OFF to go back.
option(HALO2_PERF_OB2 "Use /Ob2 for the GPU back end and toolkit kernel" ON)
if(MSVC AND HALO2_PERF_OB2)
    set_source_files_properties(src/gpu/d3d11_backend.c src/gpu/texture_decode.c
        src/gpu/texture_sampler.c src/gpu/render_scale.c PROPERTIES COMPILE_OPTIONS "/Ob2")
    if(TARGET xbox_kernel)
        target_compile_options(xbox_kernel PRIVATE /Ob2)
    endif()
endif()

# -- PERF round 3 (analysis/perf): whole-program optimisation for the GPU back
# end and the toolkit runtime libraries. The generated recomp code stays out of
# it (link time). On by default (measured -1.8 ms GPU-thread busy, l1..l5 runs);
# configure -DHALO2_PERF_LTO=OFF to go back.
option(HALO2_PERF_LTO "/GL + /LTCG for the GPU back end and toolkit libraries" ON)
if(MSVC AND HALO2_PERF_LTO)
    set_property(SOURCE src/gpu/d3d11_backend.c src/gpu/texture_decode.c
        src/gpu/texture_sampler.c src/gpu/render_scale.c APPEND PROPERTY COMPILE_OPTIONS "/GL")
    foreach(t xbox_kernel xbox_nv2a xbox_apu xbox_dsound xbox_d3d8 xbox_video xbox_usb xbox_input)
        if(TARGET ${t})
            target_compile_options(${t} PRIVATE /GL)
            set_property(TARGET ${t} APPEND PROPERTY STATIC_LIBRARY_OPTIONS /LTCG)
        endif()
    endforeach()
    target_link_options(${PROJECT_NAME} PRIVATE /LTCG /INCREMENTAL:NO)
endif()

# Halo 2 Native 1.5 settings editor (Video tab). Same ini as the F1 overlay.
add_executable(halo2_config WIN32 native/config/config.c native/config/extras.c native/config/media.c native/config/voices.c
    src/keybinds.c src/halo_ui.c src/h2_lang.c src/h2_voices.c src/settings_ui.c src/update_check.c installer/texture_job.c
    native/config/identity.c res/config.rc)
target_include_directories(halo2_config PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/installer ${CMAKE_CURRENT_BINARY_DIR}/generated)
set_target_properties(halo2_config PROPERTIES OUTPUT_NAME "Config")
target_compile_definitions(halo2_config PRIVATE H2_VOICES_NO_GAME=1)
target_link_libraries(halo2_config PRIVATE user32 gdi32 comctl32 shell32 winhttp version advapi32 bcrypt
    comdlg32 winmm mfplat mfreadwrite mfuuid ole32)
add_custom_command(TARGET halo2_config POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:halo2_config>"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>")

# The console identity and Xbox Live account (it was "Insignia Setup.exe") are config.exe's XBOX LIVE tab
# (native/config/identity.c) from 1.1.8.

# "Halo2 Updater.exe": installs a newer GitHub release, started from the F1 menu or
# Config.exe (src/update_check.c). It runs from a copy in SaveData\Update.
add_executable(halo2_updater WIN32 src/updater.c src/halo_ui.c src/h2_lang_en.c src/keybinds.c res/tools.rc)
set_target_properties(halo2_updater PROPERTIES OUTPUT_NAME "Halo2 Updater")
target_include_directories(halo2_updater PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(halo2_updater PRIVATE user32 gdi32 shell32 winhttp)

# h2server.exe: the dedicated server in the terminal it is started from (starts halo2_recomp.exe -cli beside it;
# src/h2server_launch.c). Plain halo2_recomp.exe with the server on keeps the tray icon.
add_executable(h2server src/h2server_launch.c res/tools.rc)
target_compile_definitions(h2server PRIVATE UNICODE _UNICODE)

# halo2_import.exe: Setup and RecompLauncher copy the game's files from the player's disc and title update with it,
# checking every file's pinned size and SHA-256 (installer/manifest.h, installer/gen_manifest.py).
add_executable(halo2_import installer/halo2_import.c res/tools.rc)
target_compile_definitions(halo2_import PRIVATE UNICODE _UNICODE)
target_link_libraries(halo2_import PRIVATE bcrypt shell32)
# the title update patches inside it (shipped, never committed: scripts/convert_tu_patches.py makes them). Without them
# the program looks for a patches folder beside it.
set(H2_TU_PATCH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/installer/patches)
if(EXISTS ${H2_TU_PATCH_DIR}/default.xbe.tu15.h2p AND EXISTS ${H2_TU_PATCH_DIR}/downloader.xbe.tu15.h2p)
    configure_file(installer/tu_patches.rc.in ${CMAKE_CURRENT_BINARY_DIR}/generated/tu_patches.rc @ONLY)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/generated/tu_patches.rc PROPERTIES OBJECT_DEPENDS
        "${H2_TU_PATCH_DIR}/default.xbe.tu15.h2p;${H2_TU_PATCH_DIR}/downloader.xbe.tu15.h2p")
    target_sources(halo2_import PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/tu_patches.rc)
else()
    message(WARNING "halo2_import.exe: no title update patches in installer/patches; it will need a patches folder beside it")
endif()

# halo2_mappack.exe: the map packs (and, if asked, the bonus videos) from the player's Halo 2 Multiplayer Map Pack
# disc, every file checked against its pin (installer/mappack_manifest.h, installer/gen_mappack_manifest.py).
# Installed beside the game: Setup and config.exe's EXTRAS page both run it.
add_executable(halo2_mappack installer/halo2_mappack.c res/tools.rc)
target_compile_definitions(halo2_mappack PRIVATE UNICODE _UNICODE)
target_link_libraries(halo2_mappack PRIVATE bcrypt shell32)

# halo2_voices.exe: a voice pack (Voices\\<Language>) from the player's Halo 2 disc of another region
# (installer/voices_manifest.h, scripts/gen_voices_manifest.py). config.exe's GAMEPLAY tab runs it.
add_executable(halo2_voices installer/halo2_voices.c res/tools.rc)
target_compile_definitions(halo2_voices PRIVATE UNICODE _UNICODE)
target_link_libraries(halo2_voices PRIVATE bcrypt shell32)

# halo2_vista.exe: Uplift and District, the two Halo 2 Vista multiplayer maps, built as Xbox maps from the player's own
# Vista disc and their installed game files (installer/halo2_vista.cpp, the C++ port of h2v-maps/tool; tag layouts in
# installer/h2v_layouts.h from Assembly's plugins). Setup and config.exe run it; it writes a downloadable-content
# package beside the Map Pack ones.
enable_language(CXX)
add_executable(halo2_vista installer/halo2_vista.cpp res/tools.rc)
set_target_properties(halo2_vista PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
if(MSVC)
    target_compile_options(halo2_vista PRIVATE /EHsc /bigobj)
endif()

# halo2_texture_download.exe: the hi-res texture pack's helper (from Marvel vs. Capcom 2's). Setup runs it from its
# temp folder to download the pack's .bin parts (resumable, checked against the pinned size and SHA-256), and it ships
# beside the game, where config.exe and the F1 menu run it with --install to download, unpack and install the pack
# (installer/texture_unpack.c; the LZMA SDK's decoder, third_party/lzma, public domain).
set(LZMA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lzma)
add_executable(halo2_texture_download installer/texture_download.c installer/texture_unpack.c
    ${LZMA_DIR}/7zArcIn.c ${LZMA_DIR}/7zBuf.c ${LZMA_DIR}/7zCrc.c ${LZMA_DIR}/7zCrcOpt.c ${LZMA_DIR}/7zDec.c
    ${LZMA_DIR}/7zStream.c ${LZMA_DIR}/7zAlloc.c ${LZMA_DIR}/7zFile.c ${LZMA_DIR}/LzmaDec.c ${LZMA_DIR}/Lzma2Dec.c
    ${LZMA_DIR}/CpuArch.c ${LZMA_DIR}/Bcj2.c ${LZMA_DIR}/Bra.c ${LZMA_DIR}/Bra86.c ${LZMA_DIR}/BraIA64.c
    ${LZMA_DIR}/Delta.c res/tools.rc)
target_include_directories(halo2_texture_download PRIVATE ${LZMA_DIR} ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(halo2_texture_download PRIVATE Z7_NO_METHODS_FILTERS)
target_link_libraries(halo2_texture_download PRIVATE winhttp bcrypt shell32)

# The texture pack this build installs, from installer/texture_payload.iss (written by scripts/build_texture_pack.py),
# as generated/texture_payload.h for the helper's --install: every part's URL, SHA-256 and size.
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/installer/texture_payload.iss _tp_lines REGEX "^#define ")
foreach(_tp_line IN LISTS _tp_lines)
    if(_tp_line MATCHES "^#define ([A-Za-z0-9]+) (.*)$")
        set(_TP_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()
set(_tp_urls "")
set(_tp_shas "")
set(_tp_bytes "")
foreach(_i RANGE 1 ${_TP_TexturePartCount})
    string(APPEND _tp_urls "L${_TP_TextureURL${_i}}, ")
    string(APPEND _tp_shas "L${_TP_TextureSHA256${_i}}, ")
    string(APPEND _tp_bytes "${_TP_TextureBytes${_i}}ull, ")
endforeach()
# the small update from one earlier revision (TexturePatchFrom), when this revision has one
set(_tp_patch "")
if(DEFINED _TP_TexturePatchURL)
    set(_tp_patch "#define TP_PATCH_URL L${_TP_TexturePatchURL}
#define TP_PATCH_SHA L${_TP_TexturePatchSHA256}
#define TP_PATCH_BYTES ${_TP_TexturePatchBytes}ull
#define TP_PATCH_EXTRACTED_BYTES ${_TP_TexturePatchExtractedBytes}ull
#define TP_PATCH_BASE L${_TP_TextureBaseManifestSHA256}
")
endif()
if(NOT DEFINED _TP_TextureOlderManifests)
    set(_TP_TextureOlderManifests "\"\"")
endif()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/texture_payload.h.new
"/* Generated by CMakeLists.txt from installer/texture_payload.iss; do not edit. */
#pragma once
#define TP_PARTS ${_TP_TexturePartCount}
static const wchar_t *const TP_URLS[TP_PARTS] = { ${_tp_urls}};
static const wchar_t *const TP_SHAS[TP_PARTS] = { ${_tp_shas}};
static const unsigned long long TP_BYTES[TP_PARTS] = { ${_tp_bytes}};
#define TP_DOWNLOAD_BYTES ${_TP_TextureDownloadBytes}ull
#define TP_EXTRACTED_BYTES ${_TP_TextureExtractedBytes}ull
#define TP_FILE_COUNT ${_TP_TextureFileCount}u
#define TP_MANIFEST_SHA256 L${_TP_TextureManifestSHA256}
#define TP_OLDER_MANIFESTS L${_TP_TextureOlderManifests}
#define TP_DISPLAY_VERSION ${_TP_TextureDisplayVersion}
${_tp_patch}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/generated/texture_payload.h.new
               ${CMAKE_CURRENT_BINARY_DIR}/generated/texture_payload.h COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/installer/texture_payload.iss)

# ── The disc's content downloader (Downloader.xbe) ──────────────
# Halo 2 starts it with XLaunchNewImage for "download content"; it is its own
# program here (same toolkit, GPU back end and settings), started by the
# game's hand-over and handing back to it (RECOMP_LAUNCH_MAP, kernel_bridge.c).
# Generated code: analysis-downloader/run-pipeline.ps1 -> src/downloader/gen.
file(GLOB DOWNLOADER_GEN_SOURCES CONFIGURE_DEPENDS "src/downloader/gen/*.c")
set(DOWNLOADER_SOURCES ${GAME_SOURCES})
list(REMOVE_ITEM DOWNLOADER_SOURCES src/recomp_manual.c src/h2_switch_cases.c src/h2_account.c src/h2_coop.c src/h2_coop_net.c src/h2_bot.c src/h2_bot_p2.c src/h2_bot_p3.c src/h2_bot_p4.c src/h2_server.c src/h2_first_setup.c src/h2_keys.c)
list(APPEND DOWNLOADER_SOURCES src/downloader/manual.c)
add_executable(halo2_downloader ${DOWNLOADER_SOURCES} ${DOWNLOADER_GEN_SOURCES} res/halo2.rc)
target_link_libraries(halo2_downloader PRIVATE windowscodecs ole32)     # player_shot.c: PNG
target_compile_definitions(halo2_downloader PRIVATE H2_DOWNLOADER=1 RECOMP_ABI_CHECK=1)
if(HALO2_SDL3)
    target_compile_definitions(halo2_downloader PRIVATE HALO2_SDL3=1)
endif()
if(RECOMP_DEBUG_TOOLS)
    target_compile_definitions(halo2_downloader PRIVATE RECOMP_DEBUG_TOOLS=1)
    target_link_libraries(halo2_downloader PRIVATE windowscodecs ole32)
endif()
target_include_directories(halo2_downloader PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/installer
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/downloader
    ${XBOXRECOMP_DIR}/include
    ${XBOXRECOMP_DIR}/src
)
target_link_libraries(halo2_downloader PRIVATE xboxrecomp d3d11 d3dcompiler bcrypt dxgi dxguid
    $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput> winmm shell32 dbghelp)
if(MSVC)
    target_link_options(halo2_downloader PRIVATE /LARGEADDRESSAWARE)
    target_compile_options(halo2_downloader PRIVATE /bigobj /MP8)
    if(HALO2_PERF_LTO)
        target_link_options(halo2_downloader PRIVATE /LTCG /INCREMENTAL:NO)
    endif()
endif()

# The player release: Windows subsystem (no console window; main() stays the entry point) and a .pdb named without
# the build folder.
if(MSVC AND H2_RELEASE)
    foreach(t ${PROJECT_NAME} halo2_downloader)
        set_target_properties(${t} PROPERTIES WIN32_EXECUTABLE TRUE)
        target_link_options(${t} PRIVATE /ENTRY:mainCRTStartup /PDBALTPATH:${t}.pdb)
    endforeach()
    target_link_options(halo2_import PRIVATE /PDBALTPATH:halo2_import.pdb)
    target_link_options(halo2_mappack PRIVATE /PDBALTPATH:halo2_mappack.pdb)
    target_link_options(halo2_voices PRIVATE /PDBALTPATH:halo2_voices.pdb)
    target_link_options(halo2_vista PRIVATE /PDBALTPATH:halo2_vista.pdb)
    target_link_options(halo2_texture_download PRIVATE /PDBALTPATH:halo2_texture_download.pdb)
endif()
