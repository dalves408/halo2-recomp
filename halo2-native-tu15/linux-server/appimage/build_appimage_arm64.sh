#!/bin/bash
# build_appimage_arm64.sh [build dir] [out dir]: pack the Raspberry Pi (arm64) server as Halo2-Server-aarch64.AppImage
# (2026-12-15), as build_appimage.sh does the x86_64 one: the same AppRun (Setup's window on a desktop; headless
# --install-service / --uninstall-service / --purge-service with install-service.sh's options).
# Build first: the cross build in /root/pi122 (/root/pi-toolchain.cmake, sysroot /root/pisys = Raspberry Pi OS
# Trixie, glibc 2.41). Needs appimagetool (x86_64) and the arm64 static runtime (/root/tools/runtime-aarch64,
# AppImage/type2-runtime: no libfuse2 needed on the Pi).
#
# Inside: usr/bin/{h2server, halo2_import, halo2_mappack, halo2_vista, patches/}, usr/lib/libcrypto.so.3 (RPATH $ORIGIN/../lib),
# usr/share/halo2-server/{webui, profile-template, service/, setup.py + art + disc lists}. No bundled Python: the
# Setup window runs on the Pi's own python3 + tkinter (Raspberry Pi OS with desktop has them); without them, as with
# no desktop, the server goes on with no questions.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
LS=$(cd "$HERE/.." && pwd)                      # linux-server
SRC=$(cd "$LS/.." && pwd)                       # halo2-native-tu15
B=${1:-/root/pi122}
OUT=${2:-/root/h2l/appimage-out}
TOOL=${APPIMAGETOOL:-/root/tools/appimagetool-x86_64.AppImage}
RUNTIME=${APPIMAGE_RUNTIME:-/root/tools/runtime-aarch64}
PATCHELF=${PATCHELF:-$(command -v patchelf || echo /root/jammy/usr/bin/patchelf)}
SYSROOT=${SYSROOT:-/root/pisys}
STRIP=${STRIP:-$(command -v llvm-strip-18 || command -v llvm-strip)}
NAME=Halo2-Server-aarch64.AppImage

for f in "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_vista" "$B/lcd-hub" "$TOOL" "$RUNTIME" "$PATCHELF" "$STRIP"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 1; }
done
A=$(mktemp -d)/Halo2-Server.AppDir
trap 'rm -rf "$(dirname "$A")"' EXIT
mkdir -p "$A/usr/bin/patches" "$A/usr/lib" "$A/usr/share/halo2-server/webui" "$A/usr/share/halo2-server/profile-template" \
         "$A/usr/share/halo2-server/service"

cp "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_vista" "$B/lcd-hub" "$A/usr/bin/"
"$STRIP" "$A/usr/bin/h2server" "$A/usr/bin/halo2_import" "$A/usr/bin/halo2_mappack" "$A/usr/bin/halo2_vista" "$A/usr/bin/lcd-hub"
cp "$SRC"/installer/patches/*.tu15.h2p "$A/usr/bin/patches/"
# the bots' starter memory (src/h2_bot.c starter_file: beside the program)
mkdir -p "$A/usr/bin/bot_starter"; cp "$SRC"/installer/bot_starter/*.txt "$A/usr/bin/bot_starter/"
cp -L "$SYSROOT/usr/lib/aarch64-linux-gnu/libcrypto.so.3" "$A/usr/lib/"
for f in h2server halo2_import halo2_mappack halo2_vista; do "$PATCHELF" --set-rpath '$ORIGIN/../lib' "$A/usr/bin/$f"; done

cp "$SRC/src/webui/index.html" "$A/usr/share/halo2-server/webui/"
cp "$LS/docker/profile-template/profile" "$A/usr/share/halo2-server/profile-template/"
cp "$LS"/service/install-service.sh "$LS"/service/h2server-service "$LS"/service/h2server.service \
   "$LS"/service/h2server.init "$LS"/service/h2server.default "$LS"/lcdserverhub/install/lcd-hub-install.sh \
   "$A/usr/share/halo2-server/service/"
sed -i 's/\r$//' "$A"/usr/share/halo2-server/service/*
cp "$LS/h2server.png" "$A/halo2-server.png"
cp "$LS/h2server.png" "$A/usr/bin/h2server.png"
G=$SRC/linux-game/appimage
cp "$G/setup.py" "$G/side.png" "$SRC/installer/manifest.h" "$SRC/installer/regions.h" "$SRC/installer/mappack_manifest.h" "$A/usr/share/halo2-server/"
sed -i 's/\r$//' "$A/usr/share/halo2-server/setup.py"
sed -n 's/^#define H2N_VERSION "\(.*\)"/\1/p' "$SRC/src/version.h" > "$A/usr/share/halo2-server/version"
cp "$HERE/AppRun" "$A/AppRun"
sed -i 's/\r$//' "$A/AppRun"
chmod 755 "$A/AppRun" "$A/usr/bin/"*
cat > "$A/halo2-server.desktop" <<'DESK'
[Desktop Entry]
Type=Application
Name=Halo 2 Server
Comment=Halo 2 System Link dedicated server
Exec=AppRun
Icon=halo2-server
Terminal=false
Categories=Game;
DESK

# every program is arm64 and needs no glibc newer than Raspberry Pi OS Trixie's (2.41)
for f in "$A"/usr/bin/h2server "$A"/usr/bin/halo2_import "$A"/usr/bin/halo2_mappack "$A"/usr/bin/halo2_vista "$A"/usr/lib/*.so*; do
    file "$f" | grep -q "ARM aarch64" || { echo "not arm64: $f"; exit 1; }
done
bad=$(for f in "$A"/usr/bin/h2server "$A"/usr/bin/halo2_import "$A"/usr/bin/halo2_mappack "$A"/usr/bin/halo2_vista "$A"/usr/lib/*.so*; do
      readelf --version-info -W "$f" 2>/dev/null | grep -o "GLIBC_2\.[0-9]*" | sort -t. -k2 -n -u | tail -n 1 |
      awk -v f="$f" -F. '$2 > 41 {print $0": "f}'; done)
[ -z "$bad" ] || { echo "needs a glibc newer than 2.41:"; echo "$bad"; exit 1; }
if ! command -v zsyncmake >/dev/null && [ -x /root/jammy/usr/bin/zsyncmake ]; then
    ZB=$(mktemp -d); ln -s /root/jammy/usr/bin/zsyncmake "$ZB/zsyncmake"; PATH=$PATH:$ZB
fi

mkdir -p "$OUT"
rm -f "$OUT/$NAME" "$OUT/$NAME.zsync"
(cd "$OUT" && ARCH=aarch64 "$TOOL" --appimage-extract-and-run --no-appstream --runtime-file "$RUNTIME" \
    -u "gh-releases-zsync|dalves408|halo2-recomp|latest|$NAME.zsync" "$A" "$OUT/$NAME")
ls -la "$OUT/$NAME" "$OUT/$NAME.zsync"
