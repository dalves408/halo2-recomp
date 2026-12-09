# Halo 2 Recomp dedicated server for Linux, as a container image.
#
# The image holds the server program, its web page and the disc importers only. The game's files are not in it
# and must not be: mount an install folder at /halo2. On the first start the server makes
#   /halo2/game_files/   the disc's files (default.xbe and maps/), from the player's Halo 2 disc image
#   /halo2/data/         server.ini, profiles, logs, bot memory (and the Map Pack's maps, from its disc image)
# The disc images: mounted at /setup/halo2.iso and /setup/mappack.iso (the Unraid template's two picks), or put in
# /halo2 itself (any *.iso). Or copy game_files/ from a Windows install into /halo2 instead.
#
# Build:  linux-server/docker/build.sh  (in WSL or on Linux, after linux-server/wsl_build.sh)
# Run:    see README.md next to this file. System Link finds games by LAN broadcast, so the
#         container needs the host's network: --network host.
FROM ubuntu:24.04

# Run-time libraries of h2server (ldd): OpenSSL's libcrypto, and SDL2 + libepoxy, which the
# shared toolkit links although the server opens no window and plays no sound. tzdata: log times in
# the zone given by TZ (Unraid passes TZ=Region/City) or a mounted /etc/localtime.
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends libssl3t64 libsdl2-2.0-0 libepoxy0 ca-certificates tzdata \
 && rm -rf /var/lib/apt/lists/*

COPY h2server halo2_import halo2_mappack /opt/h2server/
COPY patches/ /opt/h2server/patches/
COPY webui/index.html /opt/h2server/webui/index.html
COPY profile-template/profile /opt/h2server/profile-template/profile
COPY docker-entrypoint.sh /opt/h2server/docker-entrypoint.sh
RUN chmod 0755 /opt/h2server/h2server /opt/h2server/halo2_import /opt/h2server/halo2_mappack /opt/h2server/docker-entrypoint.sh

ENV H2_DIR=/halo2 \
    H2_GAME_ISO=/setup/halo2.iso \
    H2_MAPPACK_ISO=/setup/mappack.iso \
    PATH=/opt/h2server:$PATH
WORKDIR /halo2
VOLUME /halo2

# Optional settings (Unraid template fields):
#   PUID, PGID, UMASK      the user/group the server runs as and its file mask (default: root)
#   TZ                     time zone of the log times, e.g. Europe/Berlin
#   H2_SERVER_NAME         the name players see, used on the first start
#   H2_WEB_PORT            web page port (default 8080 or data/server.ini [web] port)
#   H2_WEB_PASSWORD        web page password (else data/server.ini [web] password; none = page off)
#   H2_GAME_ISO            the Halo 2 disc image for the first start (default /setup/halo2.iso: mount it there)
#   H2_MAPPACK_ISO         the Map Pack disc image, optional (default /setup/mappack.iso)
# The web page (TCP 8080) and System Link (UDP 30740 between servers and players; the game's own
# 3074 inside it). Informational: with --network host the program uses the host's ports directly.
EXPOSE 8080/tcp 30740/udp

# docker stop sends SIGTERM; the server writes its logs out and exits with status 0.
STOPSIGNAL SIGTERM
ENTRYPOINT ["/opt/h2server/docker-entrypoint.sh"]
