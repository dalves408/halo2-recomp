#!/bin/bash
# build_appimage.sh [build dir] [out dir]: pack the Linux server as Halo2-Server-x86_64.AppImage (2026-12-09).
# Build first with jammy_build.sh (Ubuntu 22.04 chroot, glibc 2.35: the AppImage runs on distros from 2022 on).
# Needs appimagetool + its runtime in /root/tools (or APPIMAGETOOL / APPIMAGE_RUNTIME) and patchelf.
#
# Inside: usr/bin/{h2server, halo2_import, halo2_mappack, halo2_vista, patches/}, usr/lib/ (SDL2, epoxy, libcrypto,
# a few X11 extras, libdecor: the less common libraries, found through RPATH $ORIGIN/../lib so nothing the server starts
# (xdg-open, the terminal, dialogs) inherits them), usr/share/halo2-server/{webui, profile-template},
# AppRun (first start: Setup's window on a desktop, else no questions; app menu), halo2-server.desktop,
# halo2-server.png, usr/share/halo2-server/setup.py (the game AppImage's Setup in its server mode) run by usr/python
# (Python 3.12 + Tk from the chroot: linux-game/appimage/bundle_python.py).
# AppImage catalog rules (NHL Hitz Pro's review, appimage.github.io PR 13073): no glibc newer than 2.35 (checked),
# no "linux" in the name, update information embedded with the .zsync beside the AppImage.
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

for f in "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_vista" "$B/lcd-hub" "$TOOL" "$RUNTIME" "$PATCHELF"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 1; }
done
A=$(mktemp -d)/Halo2-Server.AppDir
trap 'rm -rf "$(dirname "$A")"' EXIT
mkdir -p "$A/usr/bin/patches" "$A/usr/lib" "$A/usr/share/halo2-server/webui" "$A/usr/share/halo2-server/profile-template"

cp "$B/h2server" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_vista" "$B/lcd-hub" "$A/usr/bin/"
strip --strip-debug "$A/usr/bin/h2server"
strip "$A/usr/bin/halo2_import" "$A/usr/bin/halo2_mappack" "$A/usr/bin/halo2_vista" "$A/usr/bin/lcd-hub"
cp "$SRC"/installer/patches/*.tu15.h2p "$A/usr/bin/patches/"
# the bots' starter memory (src/h2_bot.c starter_file: beside the program)
mkdir -p "$A/usr/bin/bot_starter"; cp "$SRC"/installer/bot_starter/*.txt "$A/usr/bin/bot_starter/"
for l in libSDL2-2.0.so.0 libepoxy.so.0 libcrypto.so.3 libXinerama.so.1 libXxf86vm.so.1 libXss.so.1 libdecor-0.so.0; do
    p=$(ls "$LIBROOT"/usr/lib/x86_64-linux-gnu/$l "$LIBROOT"/lib/x86_64-linux-gnu/$l 2>/dev/null | head -n 1)
    [ -n "$p" ] || { echo "library not found: $l"; exit 1; }
    cp -L "$p" "$A/usr/lib/$l"
    strip --strip-unneeded "$A/usr/lib/$l" 2>/dev/null || true
done
for f in h2server halo2_import halo2_mappack halo2_vista; do "$PATCHELF" --set-rpath '$ORIGIN/../lib' "$A/usr/bin/$f"; done
"$PATCHELF" --set-rpath '$ORIGIN' "$A/usr/lib/libSDL2-2.0.so.0"

cp "$SRC/src/webui/index.html" "$A/usr/share/halo2-server/webui/"
# the headless service install (AppRun --install-service): the server package's installer and service files
mkdir -p "$A/usr/share/halo2-server/service"
cp "$LS"/service/install-service.sh "$LS"/service/h2server-service "$LS"/service/h2server.service \
   "$LS"/service/h2server.init "$LS"/service/h2server.default "$LS"/lcdserverhub/install/lcd-hub-install.sh \
   "$A/usr/share/halo2-server/service/"
sed -i 's/\r$//' "$A"/usr/share/halo2-server/service/*
cp "$LS/docker/profile-template/profile" "$A/usr/share/halo2-server/profile-template/"
cp "$LS/h2server.png" "$A/halo2-server.png"
cp "$LS/h2server.png" "$A/usr/bin/h2server.png"    # the tray icon (tray_linux.c: beside the program)
# Setup: the window (shared with the game's AppImage), its art, the supported discs' file lists, Python + Tk
G=$SRC/linux-game/appimage
cp "$G/setup.py" "$G/side.png" "$SRC/installer/manifest.h" "$SRC/installer/regions.h" "$SRC/installer/mappack_manifest.h" "$A/usr/share/halo2-server/"
sed -i 's/\r$//' "$A/usr/share/halo2-server/setup.py"
sed -n 's/^#define H2N_VERSION "\(.*\)"/\1/p' "$SRC/src/version.h" > "$A/usr/share/halo2-server/version"
mkdir -p "$LIBROOT/tmp/h2py"
tr -d '\r' < "$G/bundle_python.py" > "$LIBROOT/tmp/h2py/bundle_python.py"
chroot "$LIBROOT" /usr/bin/python3.12 /tmp/h2py/bundle_python.py /tmp/h2py/out
cp -a "$LIBROOT/tmp/h2py/out" "$A/usr/python"
rm -rf "$LIBROOT/tmp/h2py"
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
Categories=Game;
EOF

# no program or library may need a glibc newer than Ubuntu 22.04's (2.35)
bad=$(find "$A" -type f -exec sh -c 'head -c 4 "$1" | grep -q "ELF" && readelf --version-info -W "$1" 2>/dev/null |
      grep -o "GLIBC_2\.[0-9]*" | sort -t. -k2 -n -u | tail -n 1 | awk -v f="$1" -F. "\$2 > 35 {print \$0\": \"f}"' _ {} \;)
[ -z "$bad" ] || { echo "needs a glibc newer than 2.35 (build in the jammy chroot):"; echo "$bad"; exit 1; }
# appimagetool makes the .zsync with zsyncmake: the system's, else the chroot's
if ! command -v zsyncmake >/dev/null && [ -x "$LIBROOT/usr/bin/zsyncmake" ]; then
    ZB=$(mktemp -d); ln -s "$LIBROOT/usr/bin/zsyncmake" "$ZB/zsyncmake"; PATH=$PATH:$ZB
fi

mkdir -p "$OUT"
rm -f "$OUT/Halo2-Server-x86_64.AppImage" "$OUT/Halo2-Server-x86_64.AppImage.zsync"
(cd "$OUT" && ARCH=x86_64 "$TOOL" --appimage-extract-and-run --no-appstream --runtime-file "$RUNTIME" \
    -u 'gh-releases-zsync|dalves408|halo2-recomp|latest|Halo2-Server-x86_64.AppImage.zsync' \
    "$A" "$OUT/Halo2-Server-x86_64.AppImage")
ls -la "$OUT/Halo2-Server-x86_64.AppImage" "$OUT/Halo2-Server-x86_64.AppImage.zsync"
