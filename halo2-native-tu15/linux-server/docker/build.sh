#!/bin/bash
# build.sh [tag]: build the dedicated server image from the last Linux build (linux-server/wsl_build.sh).
# Run in WSL or on Linux with Docker. Default tag halo2-server:dev.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)                 # halo2-native-tu15
BIN=${H2_BUILD:-/root/h2l/build}/h2server
TAG=${1:-halo2-server:dev}

[ -x "$BIN" ] || { echo "no server build at $BIN (run linux-server/wsl_build.sh first)"; exit 1; }
CTX=$(mktemp -d)
trap 'rm -rf "$CTX"' EXIT
cp "$BIN" "$CTX/h2server"
strip --strip-debug "$CTX/h2server" 2>/dev/null || true     # the image does not need the debug info
# the disc importers (the first start sets game_files/ up from the player's disc images) and the TU 1.5 patches
cp "$(dirname "$BIN")/halo2_import" "$(dirname "$BIN")/halo2_mappack" "$CTX/"
strip "$CTX/halo2_import" "$CTX/halo2_mappack" 2>/dev/null || true
mkdir -p "$CTX/patches"
cp "$SRC"/installer/patches/*.tu15.h2p "$CTX/patches/"
mkdir -p "$CTX/webui"
cp "$SRC/src/webui/index.html" "$CTX/webui/index.html"
cp "$HERE/Dockerfile" "$HERE/docker-entrypoint.sh" "$CTX/"
mkdir -p "$CTX/profile-template"
cp "$HERE/profile-template/profile" "$CTX/profile-template/profile"   # settings + name only: no save data
sed -i 's/\r$//' "$CTX/docker-entrypoint.sh"                # checked out on Windows: CRLF line ends
docker build -t "$TAG" "$CTX"
docker image ls "$TAG"
