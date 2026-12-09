#!/bin/sh
# Entry point of the Halo 2 dedicated server image.
#   (no arguments)        run the server in $H2_DIR (default /halo2, the mounted install folder)
#   console [command]     talk to the running server (docker exec -it <name> h2server console)
#   anything else         passed to h2server
set -e
: "${H2_DIR:=/halo2}"

if [ "$1" = "console" ] || [ "$1" = "--help" ]; then
    exec /opt/h2server/h2server "$@"
fi

# No game_files/ yet: the server sets it up from the Halo 2 disc image ($H2_GAME_ISO, default /setup/halo2.iso,
# or any *.iso in $H2_DIR) and installs the Map Pack's maps from its disc image ($H2_MAPPACK_ISO), or says what is
# missing (linux-server/disc_setup.c). A disc image pick left empty in Unraid mounts nothing; one that names no
# file makes an empty folder there, which is not a disc image and is skipped.
if [ ! -f "$H2_DIR/game_files/default.xbe" ]; then
    echo "[docker] no game files yet in $H2_DIR: the server sets them up from your Halo 2 disc image (a few minutes)"
fi

# The web page that matches this image's server program.
mkdir -p "$H2_DIR/data/webui"
cp /opt/h2server/webui/index.html "$H2_DIR/data/webui/index.html"

# A profile to copy for the server's own profile and the bots' (a fresh install has no player profile;
# the game's built-in "Default" cannot carry the server's name). Name and settings only, no saves.
mkdir -p "$H2_DIR/data/profile-template"
cp /opt/h2server/profile-template/profile "$H2_DIR/data/profile-template/profile"

# Time zone of the log times: TZ (Region/City), else the mounted /etc/localtime (the Unraid template mounts the
# host's). An empty TZ would mean UTC to the C library, whatever /etc/localtime says: Unraid can pass TZ= empty.
if [ -z "$TZ" ]; then unset TZ; fi

# UMASK: the permission mask for the files the server writes (Unraid templates pass 000 or 022).
if [ -n "$UMASK" ]; then umask "$UMASK"; fi

# PUID / PGID (Unraid: 99 / 100, the "nobody" user and "users" group): run the server as that user, so
# the files it writes in data/ belong to it and can be edited over the network share. Without them the
# server runs as root, as before. game_files/ is only read, so it keeps its owner; the install folder itself
# becomes the user's, because the first start writes game_files/ there (through a staging folder beside it).
if [ -n "$PUID" ] && [ "$(id -u)" = "0" ]; then
    PGID="${PGID:-$PUID}"
    chown -R "$PUID:$PGID" "$H2_DIR/data"
    chown "$PUID:$PGID" "$H2_DIR"
    echo "[docker] running as user $PUID, group $PGID${UMASK:+, umask $UMASK}"
    exec setpriv --reuid="$PUID" --regid="$PGID" --clear-groups /opt/h2server/h2server -cli "$@"
fi

exec /opt/h2server/h2server -cli "$@"   # a container has no tray: the terminal (docker logs, docker attach)
