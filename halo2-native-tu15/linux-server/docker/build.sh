#!/bin/bash
# build.sh [tag] [--push]: build the dedicated server image from the headless Linux builds. Run in WSL or on Linux
# with Docker.
#   H2_BUILD_AMD64   x86-64 build folder (h2server, halo2_import, halo2_mappack, halo2_vista)   default /root/x86build
#   H2_BUILD_ARM64   ARM64 build folder (Raspberry Pi)                               default /root/pibuild
# With both: a multi-architecture image (docker buildx; --push sends it to the registry, since a multi-arch image
# cannot be loaded into the local image list). With one: a local image for that architecture.
# Build each with -DH2_HEADLESS_SDL2=<static SDL2 from linux-server/headless/build_sdl2.sh>; the ARM64 one with
# -DCMAKE_TOOLCHAIN_FILE=linux-server/headless/aarch64-linux.cmake.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)                 # halo2-native-tu15
TAG=${1:-halo2-server:dev}
PUSH=0; [ "$2" = "--push" ] && PUSH=1
AMD=${H2_BUILD_AMD64:-/root/x86build} ARM=${H2_BUILD_ARM64:-/root/pibuild}

CTX=$(mktemp -d)
trap 'rm -rf "$CTX"' EXIT
PLATFORMS=
for pair in "amd64:$AMD" "arm64:$ARM"; do
    arch=${pair%%:*} dir=${pair#*:}
    [ -x "$dir/h2server" ] || continue
    mkdir -p "$CTX/bin/$arch"
    cp "$dir/h2server" "$dir/halo2_import" "$dir/halo2_mappack" "$dir/halo2_vista" "$CTX/bin/$arch/"
    # the image does not need the debug info (llvm-strip handles both architectures)
    for f in "$CTX/bin/$arch"/*; do llvm-strip-18 --strip-debug "$f" 2>/dev/null || strip --strip-debug "$f" 2>/dev/null || true; done
    PLATFORMS="$PLATFORMS${PLATFORMS:+,}linux/$arch"
done
[ -n "$PLATFORMS" ] || { echo "no server build in $AMD or $ARM"; exit 1; }
# the disc importers' TU 1.5 patches, the web page, the profile template, the entry point
mkdir -p "$CTX/patches" "$CTX/webui" "$CTX/profile-template" "$CTX/bot_starter"
cp "$SRC"/installer/patches/*.tu15.h2p "$CTX/patches/"
cp "$SRC"/installer/bot_starter/*.txt "$CTX/bot_starter/"      # what the bots start with (src/h2_bot.c)
cp "$SRC/src/webui/index.html" "$CTX/webui/index.html"
cp "$HERE/Dockerfile" "$HERE/docker-entrypoint.sh" "$CTX/"
cp "$HERE/profile-template/profile" "$CTX/profile-template/profile"   # settings + name only: no save data
sed -i 's/\r$//' "$CTX/docker-entrypoint.sh"                # checked out on Windows: CRLF line ends
echo "platforms: $PLATFORMS"
case "$PLATFORMS" in
    *,*) if [ $PUSH = 1 ]; then docker buildx build --platform "$PLATFORMS" -t "$TAG" --push "$CTX"
         else docker buildx build --platform "$PLATFORMS" -t "$TAG" "$CTX"; echo "(built, not pushed: add --push)"; fi ;;
    *)   docker buildx build --platform "$PLATFORMS" -t "$TAG" --load "$CTX"
         [ $PUSH = 1 ] && docker push "$TAG"
         docker image ls "$TAG" ;;
esac
