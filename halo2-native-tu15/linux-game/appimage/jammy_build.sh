#!/bin/bash
# jammy_build.sh: build the Linux game in the Ubuntu 22.04 chroot (glibc 2.35, as the server's AppImage), so the
# AppImage runs on distros from 2022 on, SteamOS included. Run as root in WSL (or any Linux with the chroot).
#
# The chroot needs: clang-15, cmake, ninja, python3, libssl-dev, patchelf; SDL3 3.4.20 built in it
# (/root/b/SDL3-3.4.20/build); glslang + SPIRV-Tools built from the NDK's shaderc sources (/root/glhost, see
# glslang_host.sh); Vulkan headers in /usr/local/include. The Vulkan loader is not linked from the system (the
# chroot has none): a link-only stub libvulkan.so.1 made from the headers; at run time the player's own loader.
#   H2_SRC  halo2-native-tu15 as the chroot sees it    H2_GEN  src/recomp with the generated code
set -e
J=${JAMMY:-/root/jammy}
H2_SRC=${H2_SRC:-/mnt/c/Recomp/halo2-recomp-linux/halo2-native-tu15}
H2_GEN=${H2_GEN:-/mnt/c/Recomp/Halo2-Insig/halo2-native-tu15/src/recomp}
mountpoint -q $J/mnt/c || mount --bind /mnt/c $J/mnt/c
mountpoint -q $J/proc || mount -t proc proc $J/proc
mountpoint -q $J/dev || mount --bind /dev $J/dev
chroot $J env H2_SRC="$H2_SRC" H2_GEN="$H2_GEN" bash -c '
set -e
# the link-only Vulkan loader: every vk* entry point the headers declare, empty
if [ ! -f /root/vkstub/libvulkan.so ]; then
    mkdir -p /root/vkstub
    grep -ohE "VKAPI_CALL vk[A-Za-z0-9_]+\(" /usr/local/include/vulkan/vulkan_core.h | sed -E "s/VKAPI_CALL (vk[A-Za-z0-9_]+)\(/void \1(void) {}/" | sort -u > /root/vkstub/stub.c
    clang-15 -shared -fPIC -o /root/vkstub/libvulkan.so.1 -Wl,-soname,libvulkan.so.1 /root/vkstub/stub.c
    ln -sf libvulkan.so.1 /root/vkstub/libvulkan.so
fi
G=/root/glhost/build
S=/root/shaderc-a64/src
B=/root/jgame
mkdir -p $B
[ -f $B/build.ninja ] || cmake -S $H2_SRC/linux-game -B $B -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_C_COMPILER=clang-15 -DCMAKE_CXX_COMPILER=clang++-15 \
    -DCMAKE_C_FLAGS=-I/usr/local/include -DCMAKE_CXX_FLAGS=-I/usr/local/include \
    -DCMAKE_EXE_LINKER_FLAGS=-L/root/vkstub \
    -DSDL3_DIR=/root/b/SDL3-3.4.20/build -DH2_RECOMP_DIR=$H2_GEN \
    -DH2_SHADERC_SRC=$S -DH2_SHADERC_GEN=$S/obj/local/arm64-v8a/include \
    "-DH2_GLSLANG_LIBS=-Wl,--start-group;$G/libglslang.a;$G/libHLSL.a;$G/libOGLCompiler.a;$G/libOSDependent.a;$G/libSPIRV.a;$G/libSPIRV-Tools-opt.a;$G/libSPIRV-Tools.a;$G/libshaderc_util.a;-Wl,--end-group" \
    > /root/jgame-config.log 2>&1 || { tail -30 /root/jgame-config.log; exit 1; }
ninja -C $B -k 0 halo2 halo2_downloader halo2_import halo2_mappack halo2_voices halo2_vista halo2_texunpack halo2_delta halo2_videos h2_console_link > /root/jgame-build.log 2>&1 || true
grep -E "error:|undefined reference|FAILED" /root/jgame-build.log | head -30
ls -la $B/halo2 $B/halo2_downloader $B/halo2_import $B/halo2_mappack $B/halo2_voices $B/halo2_vista $B/halo2_texunpack $B/halo2_delta $B/halo2_videos
objdump -T $B/halo2 | grep -oE "GLIBC_[0-9.]+" | sort -Vu | tail -1
'
