#!/bin/sh
# package.sh <build folder> <arch> [out folder]: the headless server as h2server-linux-<arch>.tar.gz
# (setup, "Halo 2 Server Setup.desktop", h2server, halo2_import, halo2_mappack, halo2_vista, lcd-hub, patches/, webui/, profile-template/,
# service/). Unpack anywhere and run ./setup (or double-click Halo 2 Server Setup): a Setup window on a desktop,
# a headless install with no questions otherwise; both install the service (service/install-service.sh, systemd
# or SysV init). ./h2server -cli runs the server in the terminal instead.
set -e
BUILD=$1 ARCH=$2 OUT=${3:-.}
[ -x "$BUILD/h2server" ] && [ -n "$ARCH" ] || { echo "usage: $0 <build folder> <x86_64|arm64> [out folder]"; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)                 # halo2-native-tu15
NAME=h2server-linux-$ARCH
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
D=$T/$NAME
mkdir -p "$D/patches" "$D/webui" "$D/profile-template" "$D/service" "$D/bot_starter"
for f in h2server halo2_import halo2_mappack halo2_vista lcd-hub; do
    cp "$BUILD/$f" "$D/"
    llvm-strip-18 "$D/$f" 2>/dev/null || llvm-strip "$D/$f" 2>/dev/null || strip "$D/$f" 2>/dev/null || true
done
cp "$SRC"/installer/patches/*.tu15.h2p "$D/patches/"
cp "$SRC"/installer/bot_starter/*.txt "$D/bot_starter/"        # what the bots start with (src/h2_bot.c)
cp "$SRC/src/webui/index.html" "$D/webui/"
cp "$SRC/linux-server/docker/profile-template/profile" "$D/profile-template/"
for f in "$SRC"/linux-server/service/*; do case "$f" in *.before*|*.bak*) ;; *) cp "$f" "$D/service/" ;; esac; done   # not the backups
cp "$SRC/linux-server/lcdserverhub/install/lcd-hub-install.sh" "$D/service/"   # the LCD hub's installer (lcdserverhub repo)
# Setup (the same window as the Linux AppImages', in its service mode) and its art and disc lists
cp "$SRC/linux-game/appimage/setup.py" "$SRC/linux-game/appimage/side.png" "$SRC/installer/manifest.h" \
   "$SRC/installer/mappack_manifest.h" "$SRC/installer/regions.h" "$D/service/"
sed -n 's/^#define H2N_VERSION "\(.*\)"/\1/p' "$SRC/src/version.h" > "$D/service/version"
cp "$HERE/setup" "$D/setup"
sed -i 's/\r$//' "$D/setup" "$D/service/setup.py"
cat > "$D/Halo 2 Server Setup.desktop" <<'DESK'
[Desktop Entry]
Type=Application
Name=Halo 2 Server Setup
Comment=Install the Halo 2 Recomp server as a service
Exec=sh -c 'exec "$(dirname "$1")/setup"' sh %k
Terminal=false
Categories=Game;
DESK
sed -i 's/\r$//' "$D"/service/*.sh "$D/service/h2server-service" "$D/service/h2server.init" "$D/service/h2server.service" "$D/service/h2server.default"
chmod 755 "$D/setup" "$D/Halo 2 Server Setup.desktop" "$D"/h2server "$D"/halo2_import "$D"/halo2_mappack "$D"/halo2_vista "$D"/lcd-hub "$D"/service/*.sh "$D/service/h2server-service" "$D/service/h2server.init"
mkdir -p "$OUT"
tar czf "$OUT/$NAME.tar.gz" -C "$T" "$NAME"
ls -la "$OUT/$NAME.tar.gz"
