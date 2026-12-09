# The Linux dedicated server (h2server): the game with no window, no graphics and no sound, run as a System Link
# host with the web page and a terminal console. Linux only; the Windows game keeps ../CMakeLists.txt.
#
#   cmake -S linux-server -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build build-linux
cmake_minimum_required(VERSION 3.20)
project(h2server C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(WIN32)
    message(FATAL_ERROR "linux-server is the Linux build; Windows uses the main CMakeLists.txt")
endif()

set(H2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(XBOXRECOMP_DIR "${H2_ROOT}/../xboxrecomp-toolkit" CACHE PATH "Path to the xboxrecomp toolkit root directory")
set(XBOXRECOMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB H2_GEN_SOURCES CONFIGURE_DEPENDS "${H2_ROOT}/src/recomp/gen/*.c")
add_library(h2_gen OBJECT ${H2_GEN_SOURCES})
target_include_directories(h2_gen PRIVATE ${H2_ROOT}/src ${H2_ROOT}/src/recomp ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src)
target_compile_options(h2_gen PRIVATE -w -include stdint.h)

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
    ${H2_ROOT}/src/h2_account.c
    ${H2_ROOT}/src/h2_content.c
    ${H2_ROOT}/src/h2_release.c
    ${CMAKE_CURRENT_SOURCE_DIR}/compat/win_shim.c
    ${CMAKE_CURRENT_SOURCE_DIR}/server_stubs.c
    ${CMAKE_CURRENT_SOURCE_DIR}/server_main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/tray_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/disc_setup.c
)
add_executable(h2server ${H2_SERVER_SOURCES} $<TARGET_OBJECTS:h2_gen>)
target_include_directories(h2server BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/compat)
target_include_directories(h2server PRIVATE ${H2_ROOT}/src ${H2_ROOT}/src/recomp ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(h2server PRIVATE H2_LINUX_SERVER=1)
target_compile_options(h2server PRIVATE -Wno-deprecated-declarations -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-pointer-sign)
find_package(OpenSSL REQUIRED)
target_link_libraries(h2server PRIVATE xboxrecomp OpenSSL::Crypto m pthread dl)

# halo2_import and halo2_mappack: the Windows importers (../installer) built on Linux with installer/posix, so the
# server can set itself up from the player's disc images (server_main.c: disc_setup). The title update patches go
# beside them in patches/ (installer/patches/*.tu15.h2p).
foreach(tool halo2_import halo2_mappack)
    add_executable(${tool} ${H2_ROOT}/installer/${tool}.c ${H2_ROOT}/installer/posix/posix.c)
    target_include_directories(${tool} BEFORE PRIVATE ${H2_ROOT}/installer/posix ${H2_ROOT}/installer)
    target_compile_options(${tool} PRIVATE -Wall -Wno-unused-function -Wno-deprecated-declarations)
    target_link_libraries(${tool} PRIVATE OpenSSL::Crypto)
endforeach()
file(GLOB H2_TU_PATCHES "${H2_ROOT}/installer/patches/*.tu15.h2p")
file(COPY ${H2_TU_PATCHES} DESTINATION ${CMAKE_BINARY_DIR}/patches)
