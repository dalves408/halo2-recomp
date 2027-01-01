#!/bin/bash
# build_appimage.sh [build dir] [out dir]: pack the Linux game as Halo2-Recomp-<version>-x86_64.AppImage (+ .zsync).
# Build first with jammy_build.sh (Ubuntu 22.04 chroot, glibc 2.35: runs on distros from 2022 on and SteamOS 3).
# Needs appimagetool + its runtime in /root/tools (or APPIMAGETOOL / APPIMAGE_RUNTIME), patchelf, ImageMagick.
#
# Inside: usr/bin/{halo2, halo2_import, halo2_mappack, halo2_vista, halo2_videos, patches/}, usr/lib/{libSDL3.so.0, libcrypto.so.3} found
# through RPATH $ORIGIN/../lib, AppRun (plays, or opens Setup), usr/share/halo2-recomp/setup.py (Setup: a Tk window,
# or headless with --install) run by usr/python (Python 3.12 + Tk from the chroot, bundle_python.py: the system
# needs neither), halo2-recomp.desktop + icon.
# AppImage catalog rules (NHL Hitz Pro's review, appimage.github.io PR 13073): nothing may need a glibc newer than
# 2.35 (Ubuntu 22.04, checked below); no "linux" in the file name; update information embedded (-u) with the .zsync
# released beside the AppImage; the window starts without network, light unless the desktop is in dark mode.
# Not bundled: the Vulkan loader and GPU drivers, libstdc++, X11/Wayland/PipeWire (SDL3 opens them at run time).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
LG=$(cd "$HERE/.." && pwd)                      # linux-game
SRC=$(cd "$LG/.." && pwd)                       # halo2-native-tu15
J=${JAMMY:-/root/jammy}
B=${1:-$J/root/jgame}
OUT=${2:-/root/h2game/appimage-out}
TOOL=${APPIMAGETOOL:-/root/tools/appimagetool-x86_64.AppImage}
RUNTIME=${APPIMAGE_RUNTIME:-/root/tools/runtime-x86_64}
PATCHELF=${PATCHELF:-$(command -v patchelf || echo $J/usr/bin/patchelf)}
SDL3=${SDL3_LIB:-$J/root/b/SDL3-3.4.20/build/libSDL3.so.0}
VER=$(sed -n 's/^#define H2N_VERSION "\(.*\)"/\1/p' "$SRC/src/version.h")
[ -n "$VER" ] || { echo "no version in src/version.h"; exit 1; }
NAME=Halo2-Recomp-$VER-x86_64.AppImage
UPDATE_INFO='gh-releases-zsync|dalves408|halo2-recomp|latest|Halo2-Recomp-*-x86_64.AppImage.zsync'
# appimagetool makes the .zsync with zsyncmake: the system's, else the chroot's (it needs only an older glibc)
if ! command -v zsyncmake >/dev/null && [ -x "$J/usr/bin/zsyncmake" ]; then
    ZB=$(mktemp -d); ln -s "$J/usr/bin/zsyncmake" "$ZB/zsyncmake"; PATH=$PATH:$ZB
fi
command -v zsyncmake >/dev/null || { echo "zsyncmake missing (apt install zsync): the .zsync is released beside the AppImage"; exit 1; }
# the title update patches are never committed (derived from Microsoft's TU): from the main work tree by default
PATCHES=${PATCHES:-/mnt/c/Recomp/Halo2-Insig/halo2-native-tu15/installer/patches}
ls "$PATCHES"/*.tu15.h2p >/dev/null 2>&1 || { echo "no *.tu15.h2p in $PATCHES (set PATCHES)"; exit 1; }

for f in "$B/halo2" "$B/halo2_downloader" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_voices" "$B/halo2_vista" "$B/halo2_texunpack" "$B/halo2_delta" "$B/halo2_videos" "$B/h2_console_link" "$TOOL" "$RUNTIME" "$PATCHELF" "$SDL3"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 1; }
done
if [ "$H2_NO_PUBLIC_SERVERS" != 1 ] && grep -qa "h2: built without the public servers" "$B/halo2"; then
    echo "$B/halo2 has no public server list (private/h2_public_servers_private.h was missing when it was built)."
    echo "H2_NO_PUBLIC_SERVERS=1 packages it all the same."; exit 1
fi
A=$(mktemp -d)/Halo2-Recomp.AppDir
trap 'rm -rf "$(dirname "$A")"' EXIT
mkdir -p "$A/usr/bin/patches" "$A/usr/lib"

cp "$B/halo2" "$B/halo2_downloader" "$B/halo2_import" "$B/halo2_mappack" "$B/halo2_voices" "$B/halo2_vista" "$B/halo2_texunpack" "$B/halo2_delta" "$B/halo2_videos" "$B/h2_console_link" "$A/usr/bin/"
strip --strip-debug "$A/usr/bin/halo2" "$A/usr/bin/halo2_downloader"
strip "$A/usr/bin/halo2_import" "$A/usr/bin/halo2_mappack" "$A/usr/bin/halo2_voices" "$A/usr/bin/halo2_vista" "$A/usr/bin/halo2_texunpack" "$A/usr/bin/halo2_delta" "$A/usr/bin/halo2_videos" "$A/usr/bin/h2_console_link"
cp "$PATCHES"/*.tu15.h2p "$A/usr/bin/patches/"
# the bots' starter memory (src/h2_bot.c starter_file: beside the program)
mkdir -p "$A/usr/bin/bot_starter"; cp "$SRC"/installer/bot_starter/*.txt "$A/usr/bin/bot_starter/"
# the starter shader lists the Vulkan renderer reads from the install folder at launch (part1.c rc_prebuild_start):
# recorded on Android, the same renderer (SPIR-V, any GPU). AppRun copies them in when missing or changed.
mkdir -p "$A/usr/share/halo2-recomp"
# the Windows list converted to desktop Vulkan keys + Android's desktop-kind keys (made with
# scripts/convert_shader_keys.py to-vulkan; corrected from the shader form with its prune command)
cp "$SRC/linux-game/appimage/shader_keys_linux.bin" "$A/usr/share/halo2-recomp/shader_keys.bin"
cp "$SRC/android/shader_vs_pack.bin" "$A/usr/share/halo2-recomp/shader_vs_pack.bin"
# Setup: the window, its art, the Steam library art (a Steam Deck's Game Mode), and the supported discs' file lists
cp "$HERE/setup.py" "$HERE/settings_app.py" "$HERE/h2_identity.py" "$SRC/lang/ui_strings.json" "$SRC/lang/settings_app_strings.json" "$HERE/side.png" "$HERE"/steam_*.png "$SRC/installer/texture_payload.iss" "$SRC/installer/manifest.h" "$SRC/installer/regions.h" "$SRC/installer/mappack_manifest.h" "$A/usr/share/halo2-recomp/"
sed -i 's/\r$//' "$A/usr/share/halo2-recomp/setup.py" "$A/usr/share/halo2-recomp/settings_app.py" "$A/usr/share/halo2-recomp/h2_identity.py"
echo "$VER" > "$A/usr/share/halo2-recomp/version"
# Python 3.12 + Tk, made inside the chroot (its ldd sees the chroot's libraries)
mkdir -p "$J/tmp/h2py"
tr -d '\r' < "$HERE/bundle_python.py" > "$J/tmp/h2py/bundle_python.py"
chroot "$J" /usr/bin/python3.12 /tmp/h2py/bundle_python.py /tmp/h2py/out
cp -a "$J/tmp/h2py/out" "$A/usr/python"
rm -rf "$J/tmp/h2py"
cp -L "$SDL3" "$A/usr/lib/libSDL3.so.0"
p=$(ls "$J"/usr/lib/x86_64-linux-gnu/libcrypto.so.3 "$J"/lib/x86_64-linux-gnu/libcrypto.so.3 2>/dev/null | head -n 1)
[ -n "$p" ] || { echo "library not found: libcrypto.so.3"; exit 1; }
cp -L "$p" "$A/usr/lib/libcrypto.so.3"
strip --strip-unneeded "$A/usr/lib/"*.so* 2>/dev/null || true
for f in halo2 halo2_downloader halo2_import halo2_mappack halo2_voices halo2_videos; do "$PATCHELF" --set-rpath '$ORIGIN/../lib' "$A/usr/bin/$f"; done

convert "$SRC/res/halo2.png" -resize 256x256 "$A/halo2-recomp.png"
cp "$A/halo2-recomp.png" "$A/usr/bin/h2server.png"     # tray_linux.c's dialogs look beside the program
cp "$HERE/AppRun" "$A/AppRun"
# RecompLauncher reads /recomplauncher.json from the AppImage (the Linux download has no ZIP beside it): the same
# file as the Windows ZIP's, from scripts/recomplauncher_manifest.py
python3 "$SRC/scripts/recomplauncher_manifest.py" --version "$VER" --json-only > "$A/recomplauncher.json"
python3 -c 'import json,sys; m=json.load(open(sys.argv[1])); assert m["start"]["program"][1].endswith(".AppImage")' \
    "$A/recomplauncher.json" || { echo "recomplauncher.json: no AppImage in start"; exit 1; }
sed -i 's/\r$//' "$A/AppRun"
chmod 755 "$A/AppRun" "$A/usr/bin/"*
cat > "$A/halo2-recomp.desktop" <<'DESK'
[Desktop Entry]
Type=Application
Name=Halo 2
Comment=Halo 2 Recomp
Exec=AppRun
Icon=halo2-recomp
Terminal=false
Categories=Game;
DESK

# no program or library may need a glibc newer than Ubuntu 22.04's (2.35): the catalog tests on the oldest LTS
bad=$(find "$A" -type f -exec sh -c 'head -c 4 "$1" | grep -q "ELF" && readelf --version-info -W "$1" 2>/dev/null |
      grep -o "GLIBC_2\.[0-9]*" | sort -t. -k2 -n -u | tail -n 1 | awk -v f="$1" -F. "\$2 > 35 {print \$0\": \"f}"' _ {} \;)
[ -z "$bad" ] || { echo "needs a glibc newer than 2.35 (build in the jammy chroot):"; echo "$bad"; exit 1; }

mkdir -p "$OUT"
rm -f "$OUT"/Halo2-Recomp-*x86_64.AppImage "$OUT"/Halo2-Recomp-*x86_64.AppImage.zsync
(cd "$OUT" && ARCH=x86_64 "$TOOL" --appimage-extract-and-run --no-appstream --runtime-file "$RUNTIME" \
    -u "$UPDATE_INFO" "$A" "$OUT/$NAME")
[ -f "$OUT/$NAME.zsync" ] || { echo "$NAME.zsync was not made"; exit 1; }
ls -la "$OUT/$NAME" "$OUT/$NAME.zsync"
