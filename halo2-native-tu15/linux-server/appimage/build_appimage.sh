#!/bin/bash
# build_appimage.sh [build dir] [out dir]: pack the Linux server as Halo2-Server-x86_64.AppImage (2026-12-09).
# Build first with jammy_build.sh (Ubuntu 22.04 chroot, glibc 2.35: the AppImage runs on distros from 2022 on).
# Needs appimagetool + its runtime in /root/tools (or APPIMAGETOOL / APPIMAGE_RUNTIME) and patchelf.
#
# Inside: usr/bin/{h2server, halo2_import, halo2_mappack, patches/}, usr/lib/ (SDL2, epoxy, libcrypto,
# a few X11 extras, libdecor: the less common libraries, found through RPATH $ORIGIN/../lib so nothing the server starts
# (xdg-open, the terminal, dialogs) inherits them), usr/share/halo2-server/{webui, profile-template},
# AppRun (first start: folder, disc images, app menu), halo2-server.desktop, halo2-server.png.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
LS=$(cd "$HERE/.." && pwd)                      # linux-server
SRC=$(cd "$LS/.." && pwd)                       # halo2-native-tu15
B=${1:-/root/jammy/root/jbuild}
OUT=${2:-/root/h2l/appimage-out}
TOOL=${APPIMAGETOOL:-/root/tools/appimagetool-x86_64.AppImage}
RUNTIME=${APPIMAGE_RUNTIME:-/root/tools/runtime-x86_64}
PATCHELF=${PATCHELF:-$(command -v patchelf || echo /root/jammy/usr/bin/patchelf)}
LIBROOT=${LIBROOT:-/root/jammy}                 # where the bundled libraries come from (the build's system)

for f in "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$TOOL" "$RUNTIME" "$PATCHELF"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 1; }
done
A=$(mktemp -d)/Halo2-Server.AppDir
trap 'rm -rf "$(dirname "$A")"' EXIT
mkdir -p "$A/usr/bin/patches" "$A/usr/lib" "$A/usr/share/halo2-server/webui" "$A/usr/share/halo2-server/profile-template"

cp "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$A/usr/bin/"
strip --strip-debug "$A/usr/bin/h2server"
strip "$A/usr/bin/halo2_import" "$A/usr/bin/halo2_mappack"
cp "$SRC"/installer/patches/*.tu15.h2p "$A/usr/bin/patches/"
for l in libSDL2-2.0.so.0 libepoxy.so.0 libcrypto.so.3 libXinerama.so.1 libXxf86vm.so.1 libXss.so.1 libdecor-0.so.0; do
    p=$(ls "$LIBROOT"/usr/lib/x86_64-linux-gnu/$l "$LIBROOT"/lib/x86_64-linux-gnu/$l 2>/dev/null | head -n 1)
    [ -n "$p" ] || { echo "library not found: $l"; exit 1; }
    cp -L "$p" "$A/usr/lib/$l"
    strip --strip-unneeded "$A/usr/lib/$l" 2>/dev/null || true
done
for f in h2server halo2_import halo2_mappack; do "$PATCHELF" --set-rpath '$ORIGIN/../lib' "$A/usr/bin/$f"; done
"$PATCHELF" --set-rpath '$ORIGIN' "$A/usr/lib/libSDL2-2.0.so.0"

cp "$SRC/src/webui/index.html" "$A/usr/share/halo2-server/webui/"
cp "$LS/docker/profile-template/profile" "$A/usr/share/halo2-server/profile-template/"
cp "$LS/h2server.png" "$A/halo2-server.png"
cp "$LS/h2server.png" "$A/usr/bin/h2server.png"    # the tray icon (tray_linux.c: beside the program)
cp "$HERE/AppRun" "$A/AppRun"
sed -i 's/\r$//' "$A/AppRun"
chmod 755 "$A/AppRun" "$A/usr/bin/"*
cat > "$A/halo2-server.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Halo 2 Server
Comment=Halo 2 System Link dedicated server
Exec=AppRun
Icon=halo2-server
Terminal=false
Categories=Game;Network;
EOF

mkdir -p "$OUT"
ARCH=x86_64 "$TOOL" --appimage-extract-and-run --no-appstream --runtime-file "$RUNTIME" "$A" "$OUT/Halo2-Server-x86_64.AppImage"
ls -la "$OUT/Halo2-Server-x86_64.AppImage"
