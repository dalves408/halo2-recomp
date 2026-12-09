#!/bin/bash
# jb.sh: build the Linux server in the Ubuntu 22.04 chroot (glibc 2.35) for the AppImage
J=/root/jammy
mountpoint -q $J/mnt/c || mount --bind /mnt/c $J/mnt/c
mountpoint -q $J/proc || mount -t proc proc $J/proc
mountpoint -q $J/dev || mount --bind /dev $J/dev
chroot $J bash -c '
export CC=clang-15
S=/mnt/c/Recomp/Halo2-Insig/halo2-native-tu15/linux-server
B=/root/jbuild
mkdir -p $B
[ -f $B/build.ninja ] || cmake -S $S -B $B -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo > /root/jconfig.log 2>&1 || { tail -30 /root/jconfig.log; exit 1; }
cmake --build $B --parallel 8 > /root/jbuild.log 2>&1
echo "exit $?"
grep -E "error:|undefined reference" /root/jbuild.log | head -20
ls -la $B/h2server $B/halo2_import $B/halo2_mappack 2>&1
'
