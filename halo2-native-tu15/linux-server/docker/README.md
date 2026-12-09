# Halo 2 Recomp dedicated server in Docker

The Linux dedicated server (`h2server`) as a container image. It runs the same server as the
Windows one: System Link lobby, playlist, bots, web page and console. It needs no GPU, sound
device or controllers, and it waits in the lobby until a player from another PC joins.

## What goes where

The image holds only the server program, its web page and the disc importers. The game's files
are not in the image, and you must not add them. Mount an install folder at `/halo2`:

| Path in the container | What it is |
|---|---|
| `/halo2/game_files/` | The disc's files (`default.xbe`, `maps/`, ...). Made on the first start from your Halo 2 disc image, or copied from a Halo 2 Recomp install. |
| `/halo2/data/` | Made on the first start: `server.ini`, profiles (`UDATA`), logs, bot memory, and the Map Pack's maps (`TDATA`). Copying `data/` from a Windows server install keeps its settings, profiles and bot memory. |
| `/setup/halo2.iso` | Optional: your Halo 2 disc image (USA/Europe), for the first start. |
| `/setup/mappack.iso` | Optional: your Halo 2 Multiplayer Map Pack disc image. |

### The first start: from your disc images

With no `game_files/` yet, the server sets it up from your Halo 2 disc image (`.iso` or `.xiso`):
it copies the 79 files the game uses (about 4.7 GB), checks each one against its known SHA-256,
and makes title update 1.5 from the disc with the included patch. Then it installs the Map Pack's
maps from the Map Pack disc image, if there is one. This takes a few minutes, once; the log shows
the progress. The disc images are only read, and can be removed afterwards.

Give it the disc images either way:

- mount them: `-v /path/Halo2.iso:/setup/halo2.iso:ro -v /path/MapPack.iso:/setup/mappack.iso:ro`, or
- put them in the install folder (any `*.iso` or `*.xiso` there is tried).

Or copy `game_files/` from a Windows install in, for example, `/srv/halo2/game_files`. The
install's `game_files\maps` may be a link to another folder: copy the files, not the link
(`cp -rL`). The Map Pack's maps can still come from its disc image then.

## Run

```sh
docker run -d --name halo2-server --network host \
  -v /srv/halo2:/halo2 -e H2_SERVER_NAME="My Halo 2 Server" \
  --restart on-failure ghcr.io/dalves408/halo2-server:latest
```

The image is published as `ghcr.io/dalves408/halo2-server` (`latest`, or a version such as `1.2.0`).
Or with compose (`docker-compose.yml` here, also on the release page): `docker compose up -d`.

- **`--network host` is required.** System Link finds games by LAN broadcast, which does not
  cross Docker's default bridge network. With host networking, the server uses the host's ports:
  UDP 30740 for System Link and TCP 8080 for the web page.
- `H2_SERVER_NAME` is the name players see in the game list. It is used on the first start only;
  after that the name is kept in `data/server.ini` (`[server] name=`) and can be changed on the
  web page.
- The web page is at `http://<host>:8080/`. Its password is in `data/server.ini` under `[web]`,
  or set it with `-e H2_WEB_PASSWORD=...`. With no password the page is off.

Optional settings (`-e NAME=value`):

| Setting | What it does |
| --- | --- |
| `H2_SERVER_NAME` | Name in the game list (first start only). |
| `H2_WEB_PASSWORD` | Web page password; wins over `data/server.ini`, and is not written to disk. |
| `H2_WEB_PORT` | Web page port (default 8080). |
| `PUID`, `PGID` | Run the server as this user and group; `data/` is given to them. Default: root. |
| `UMASK` | Permission mask for the files the server writes. |
| `TZ` | Time zone of the log times, for example `Europe/Berlin`. |

## Console and logs

```sh
docker exec -it halo2-server h2server console          # the server's console
docker exec halo2-server h2server console status       # one command
docker logs -f halo2-server                            # the server's lines (also in data/logs/server.log)
tail -f /srv/halo2/data/logs/server.log                # the server log
```

`docker stop halo2-server` shuts the server down cleanly (SIGTERM; exit status 0).

Log times are in UTC unless a time zone is given: `-e TZ=Europe/Berlin`, or mount the host's with `-v /etc/localtime:/etc/localtime:ro` (already in `docker-compose.yml`).

## Unraid

`unraid/halo2-server.xml` is a template (also on the release page as `halo2-server-unraid.xml`). Until it is
listed in Community Applications, install it by hand:

1. Copy the template to `/boot/config/plugins/dockerMan/templates-user/my-halo2-server.xml`.
2. Docker > Add Container > Template: **halo2-server**.
3. **Halo 2 disc image**: pick your Halo 2 `.iso` on the array. **Map Pack disc image** (optional):
   pick the Map Pack's `.iso`. Set a server name and a web page password, then Apply.
4. The first start sets up the game files (a few minutes; the log button shows the progress).
   After that the two picks can be left empty.

- Network type: **Host**, or **br0** (the container gets its own address on the LAN). Not Bridge:
  players would not see the server.
- It runs as `nobody:users` (PUID 99, PGID 100), so `data/` can be edited over the appdata share.
- The log button shows the server log. For the server console, open the container's Console and run `h2server console`.
- With Host networking, pick a free web page port if 8080 is taken by another container.
- Log times follow the Unraid server's time zone (the template mounts its `/etc/localtime`), or set **Time zone**
  (`TZ`, for example `America/Los_Angeles`).

## Firewall

The host's firewall must let UDP 30740 in (System Link) and TCP 8080 (web page, if you use it
from another machine). Players on the internet reach the server over Tailscale or XLink Kai, as
with the Windows server; see `[network]` in `data/server.ini`.

## Build the image

On Linux or in WSL, with Docker installed:

```sh
bash linux-server/wsl_build.sh          # builds /root/h2l/build/h2server
bash linux-server/docker/build.sh       # builds the image halo2-server:dev
```

`build.sh` takes the image tag as its argument. `H2_BUILD` points it at another build folder.

## Requirements

- x86-64 Linux (the recompiled game code is x86-64 only).
- About 150 MB of memory and half a CPU core while waiting in the lobby; about one core in a match.
- No GPU, sound card or display.

## Without Docker (a Linux desktop)

`h2server` can also run straight from an install folder (`game_files/` and `data/`, as above).
Unpack the server, put your Halo 2 disc image (and the Map Pack's, optional) beside `h2server`,
and start it: the first start sets up `game_files/` and the maps from them. `halo2_import`,
`halo2_mappack` and `patches/` must stay next to `h2server`.

- `h2server`: on a desktop it puts an icon in the panel's tray, like the Windows server, with
  Open UI (the web page, already signed in), Console (a terminal running `h2server console`) and
  Quit. The icon needs GTK 3 and `libayatana-appindicator3-1` (GNOME also needs the AppIndicator
  extension). Without them, or with no desktop (ssh), it says why and runs in its terminal.
- `h2server -cli`: the server in this terminal only, with no tray icon. The image always runs it so.

Put `h2server.png` (from `linux-server/`) next to the program to give the icon the Halo 2 picture.
