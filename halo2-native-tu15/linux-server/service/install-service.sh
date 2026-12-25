#!/bin/sh
# Installs the Halo 2 Recomp dedicated server as a headless service: systemd where it runs, else SysV init.
# Run as root from the server folder (h2server, halo2_import, halo2_mappack, patches/, webui/, service/), or from the
# AppImage (Halo2-Server-x86_64 or -aarch64 for a Raspberry Pi): --install-service [the options below] stages the same folder from
# itself (usr/ with its libraries, the programs as links into it) and runs this as root. H2_ISO_SEARCH: one more
# folder where disc images are looked for (the AppImage's own folder).
#
#   sudo ./service/install-service.sh [--dir /srv/halo2] [--user halo2] [--name "My Halo 2 Server"]
#                                     [--iso /path/Halo2.iso] [--mappack-iso /path/MapPack.iso] [--vista-iso /path/Vista.iso] [--no-start]
#                                     [--init systemd|sysv] [--no-firewall] [--lcd] [--no-setup]
#   sudo ./service/install-service.sh --uninstall      (keeps the install folder: game files, settings, profiles)
#   sudo ./service/install-service.sh --purge [--yes]  everything: the service, the program, the install folder (game
#                                     files, saves, profiles, logs), /etc/default/h2server, the service's user and the
#                                     firewall openings. Asks first (type yes) unless --yes. Disc images outside the
#                                     install folder are not touched.
#
# Finds the disc images: --iso / --mappack-iso, else any beside this folder or in the folder this is run from, and
# sets up the game files from them right away, with progress here ([SETUP] NN% lines; --no-setup: at the service's
# first start). Asks nothing: headless systems (and ../setup, the Setup window's) run it as it is.
# Puts the program in /opt/h2server, makes the user and the install folder, writes /etc/default/h2server (only
# when there is none yet: an update keeps your settings), opens UDP 30740-30747 (System Link) and TCP 8080 (web page) when
# ufw or firewalld is on, and enables and starts the service.
set -e
DIR_SET=0 USER_SET=0 DIR=/srv/halo2 USER_NAME=halo2 NAME= ISO= MPISO= START=1 UNINSTALL=0 PURGE=0 YES=0 INIT= FIREWALL=1 LCD=0 SETUP=1
while [ $# -gt 0 ]; do
    case "$1" in
        --dir) DIR=$2; DIR_SET=1; shift ;;
        --user) USER_NAME=$2; USER_SET=1; shift ;;
        --name) NAME=$2; shift ;;
        --iso) ISO=$2; shift ;;
        --mappack-iso) MPISO=$2; shift ;;
        --vista-iso) VISO=$2; shift ;;
        --no-start) START=0 ;;
        --no-firewall) FIREWALL=0 ;;           # leave ufw / firewalld alone
        --lcd) LCD=1 ;;
        --no-setup) SETUP=0 ;;                  # the game files at the service's first start instead                         # Raspberry Pi: a Waveshare 1.3inch LCD HAT shows the server's status
        --init) INIT=$2; shift ;;              # systemd or sysv (default: systemd if it is running)
        --uninstall) UNINSTALL=1 ;;
        --purge) UNINSTALL=1; PURGE=1 ;;
        --yes|-y) YES=1 ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "unknown option: $1 (--help)"; exit 2 ;;
    esac
    shift
done
[ "$(id -u)" = 0 ] || { echo "Run this as root (sudo)."; exit 1; }
RUN_DIR=$(pwd)      # where this was run from: disc images there are found too
# an update keeps the install's folder and user (from /etc/default/h2server) unless --dir / --user say otherwise
if [ -f /etc/default/h2server ]; then
    v=$(sed -n 's/^H2_DIR=["]*\([^"]*\)["]*$/\1/p' /etc/default/h2server | tail -n 1)
    [ $DIR_SET = 0 ] && [ -n "$v" ] && DIR=$v
    v=$(sed -n 's/^H2_USER=["]*\([^"]*\)["]*$/\1/p' /etc/default/h2server | tail -n 1)
    [ $USER_SET = 0 ] && [ -n "$v" ] && USER_NAME=$v
fi
SRC=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
OPT=/opt/h2server
if [ -z "$INIT" ]; then if [ -d /run/systemd/system ]; then INIT=systemd; else INIT=sysv; fi; fi
case "$INIT" in systemd|sysv) ;; *) echo "--init: systemd or sysv"; exit 2 ;; esac

if [ $PURGE = 1 ]; then
    # what goes: say it, and ask (the game files and every save and profile in the install folder go too)
    PORT=$(sed -n 's/^[[:space:]]*H2_WEB_PORT=["]*\([0-9][0-9]*\).*/\1/p' /etc/default/h2server 2>/dev/null | tail -n 1)
    : "${PORT:=8080}"
    DIR=$(readlink -f "$DIR" 2>/dev/null || printf '%s' "$DIR")
    case "$DIR" in
        ""|/|/bin|/boot|/dev|/etc|/home|/lib*|/media|/mnt|/opt|/proc|/root|/run|/sbin|/srv|/sys|/tmp|/usr|/usr/*|/var)
            echo "Not removing the install folder \"$DIR\" (a system folder). Remove it by hand if it is the server's."
            DIR= ;;
    esac
    if [ -n "$DIR" ] && [ -d "$DIR" ] && [ ! -d "$DIR/game_files" ] && [ ! -d "$DIR/data" ]; then
        echo "Not removing $DIR: it has no game_files/ or data/ (not a Halo 2 server folder)."
        DIR=
    fi
    DEL_USER=
    if id "$USER_NAME" >/dev/null 2>&1 && [ "$USER_NAME" != root ]; then
        home=$(getent passwd "$USER_NAME" | cut -d: -f6)
        # only the user this made (its home is the install folder)
        [ -n "$DIR" ] && [ "$(readlink -f "$home" 2>/dev/null || printf '%s' "$home")" = "$DIR" ] && DEL_USER=$USER_NAME
    fi
    echo "This removes the Halo 2 server completely:"
    echo "  the service h2server and the program in $OPT"
    [ -n "$DIR" ] && [ -d "$DIR" ] && echo "  the install folder $DIR ($(du -sh "$DIR" 2>/dev/null | cut -f1): game files, saves, profiles, logs, settings)"
    if [ -n "$DIR" ]; then
        for f in "$DIR"/*.iso "$DIR"/*.ISO "$DIR"/*.xiso "$DIR"/*.XISO; do [ -f "$f" ] && echo "    with the disc image $(basename "$f") in it"; done
    fi
    echo "  /etc/default/h2server (the server's settings)"
    [ -n "$DEL_USER" ] && echo "  the user $DEL_USER"
    echo "  the firewall openings (UDP 30740-30747, TCP $PORT) when ufw or firewalld is on"
    if [ $YES = 0 ]; then
        if [ -t 0 ]; then
            printf 'Type yes to remove all of it: '
            read -r answer
            [ "$answer" = yes ] || { echo "Nothing removed."; exit 1; }
        else
            echo "Nothing removed: run it in a terminal to be asked, or add --yes."
            exit 1
        fi
    fi
fi

# The LCD HAT's hub (the user, 2026-12-18): its own service, on the screen from boot, listing the game servers on
# this Pi. It comes from the lcdserverhub repo (linux-server/lcdserverhub), shared with the MvC2 room server; its
# lcd-hub-install.sh (next to this script) installs it and registers Halo 2 on it. Picking "Halo 2" there opens this
# server's screens; its "Back to the hub" and screen timeout return to it.
HUB_SH=$(dirname "$(readlink -f "$0")")/lcd-hub-install.sh
hub_install() {
    if [ -f "$OPT/lcd-hub" ]; then hub_from=$OPT/lcd-hub; else hub_from=$OPT/h2server; fi   # h2server runs it as lcd-hub too
    [ -f "$HUB_SH" ] || { echo "The LCD hub's installer ($HUB_SH) is missing."; return 1; }
    sh "$HUB_SH" install "$hub_from" --user "$USER_NAME" && sh "$HUB_SH" register halo2 "Halo 2" h2server 3FA7E0
}
# Halo 2 leaves the hub; the hub goes too when no other server is registered here
hub_unregister() {
    if [ -f "$HUB_SH" ]; then sh "$HUB_SH" unregister halo2
    elif [ -f /etc/lcd-hub.d/halo2.conf ]; then rm -f /etc/lcd-hub.d/halo2.conf && echo "Removed /etc/lcd-hub.d/halo2.conf."; fi
    return 0
}

if [ $UNINSTALL = 1 ]; then
    if [ $INIT = systemd ]; then
        systemctl disable --now h2server 2>/dev/null || true
        rm -f /etc/systemd/system/h2server.service; systemctl daemon-reload
    else
        /etc/init.d/h2server stop 2>/dev/null || true
        if command -v update-rc.d >/dev/null; then update-rc.d -f h2server remove
        elif command -v chkconfig >/dev/null; then chkconfig --del h2server
        elif command -v rc-update >/dev/null; then rc-update del h2server default; fi
        rm -f /etc/init.d/h2server
    fi
    rm -f /etc/polkit-1/rules.d/50-h2server-power.rules     # the LCD HAT power rule (--lcd)
    hub_unregister
    rm -rf "$OPT"
    [ "$(readlink /usr/local/bin/h2server 2>/dev/null)" = "$OPT/h2server" ] && rm -f /usr/local/bin/h2server
    if [ $PURGE = 0 ]; then
        echo "Removed the service and $OPT. Kept /etc/default/h2server and the install folder."
        exit 0
    fi
    [ -n "$DIR" ] && [ -d "$DIR" ] && rm -rf "${DIR:?}" && echo "Removed $DIR."
    rm -f /etc/default/h2server
    if [ -n "$DEL_USER" ]; then
        pkill -u "$DEL_USER" 2>/dev/null || true
        if command -v userdel >/dev/null; then userdel "$DEL_USER" 2>/dev/null; else deluser "$DEL_USER" 2>/dev/null; fi
        getent group "$DEL_USER" >/dev/null && { groupdel "$DEL_USER" 2>/dev/null || delgroup "$DEL_USER" 2>/dev/null; }
        echo "Removed the user $DEL_USER."
    fi
    if command -v ufw >/dev/null && grep -q '^ENABLED=yes' /etc/ufw/ufw.conf 2>/dev/null; then
        ufw delete allow 30740:30747/udp >/dev/null 2>&1; ufw delete allow "$PORT/tcp" >/dev/null 2>&1
        echo "Closed UDP 30740-30747 and TCP $PORT in ufw."
    elif command -v firewall-cmd >/dev/null && systemctl is-active --quiet firewalld 2>/dev/null; then
        firewall-cmd --permanent --remove-port=30740-30747/udp >/dev/null 2>&1
        firewall-cmd --permanent --remove-port="$PORT/tcp" >/dev/null 2>&1
        firewall-cmd --reload >/dev/null 2>&1
        echo "Closed UDP 30740-30747 and TCP $PORT in firewalld."
    fi
    echo "The Halo 2 server is removed completely."
    exit 0
fi

[ -x "$SRC/h2server" ] || { echo "No h2server in $SRC: run this from the server folder."; exit 1; }

# the program
was_running=0
if [ $INIT = systemd ] && systemctl is-active --quiet h2server 2>/dev/null; then was_running=1; systemctl stop h2server; fi
if [ $INIT = sysv ] && [ -x /etc/init.d/h2server ] && /etc/init.d/h2server status >/dev/null 2>&1; then was_running=1; /etc/init.d/h2server stop; fi
mkdir -p "$OPT"
if [ -d "$SRC/usr/bin" ]; then
    # from the AppImage: its usr/ (the programs find their libraries in usr/lib), the programs as links into it
    rm -rf "${OPT:?}/usr"
    cp -a "$SRC/usr" "$OPT/usr"
    for f in h2server halo2_import halo2_mappack halo2_vista lcd-hub; do [ -f "$SRC/usr/bin/$f" ] && { rm -f "$OPT/$f"; ln -s "usr/bin/$f" "$OPT/$f"; }; done
else
    for f in h2server halo2_import halo2_mappack halo2_vista lcd-hub; do [ -f "$SRC/$f" ] && { rm -f "$OPT/$f"; install -m 755 "$SRC/$f" "$OPT/$f"; }; done
    rm -rf "${OPT:?}/usr"     # an AppImage install before
fi
install -m 755 "$SRC/service/h2server-service" "$OPT/h2server-service"
for d in patches webui profile-template bot_starter; do [ -d "$SRC/$d" ] && { rm -rf "${OPT:?}/$d"; cp -r "$SRC/$d" "$OPT/$d"; }; done
ln -sf "$OPT/h2server" /usr/local/bin/h2server

# the user and the install folder
if ! id "$USER_NAME" >/dev/null 2>&1; then
    if command -v useradd >/dev/null; then useradd --system --home-dir "$DIR" --no-create-home --shell /usr/sbin/nologin "$USER_NAME"
    else adduser -S -H -h "$DIR" -s /sbin/nologin "$USER_NAME"; fi     # BusyBox / Alpine
    echo "Made the user $USER_NAME."
fi
mkdir -p "$DIR/data"
chown "$USER_NAME:" "$DIR" "$DIR/data"
chown -R "$USER_NAME:" "$DIR/data"

# the disc images for the first start (every build looks the same way, 2026-12-15): --iso / --mappack-iso, else
# any disc image beside this package or in the folder this was run from. The images are never copied (the user,
# 2026-12-15): the game files are set up from them where they are. The service runs as $USER_NAME, which often
# cannot read a home folder (Fedora, Nobara: 700): then the setup here runs as root and hands the files to
# $USER_NAME (a --no-setup install sets them up here anyway in that case). The server tells the Halo 2 disc and the
# Map Pack's apart itself.
can_read() { su -s /bin/sh -c 'test -r "$0"' "$USER_NAME" "$1" 2>/dev/null; }
G= M= V= UNREAD=0
if [ ! -f "$DIR/game_files/default.xbe" ]; then
    LIST=
    if [ -n "$ISO$MPISO$VISO" ]; then
        for f in "$ISO" "$MPISO" "$VISO"; do [ -n "$f" ] && { [ -f "$f" ] || { echo "Disc image not found: $f"; exit 1; }; }; done
        LIST="${ISO:+$(readlink -f "$ISO")}
${MPISO:+$(readlink -f "$MPISO")}
${VISO:+$(readlink -f "$VISO")}"
    else
        for d in "$SRC" "$RUN_DIR" ${H2_ISO_SEARCH:+"$H2_ISO_SEARCH"}; do
            for f in "$d"/*.iso "$d"/*.ISO "$d"/*.xiso "$d"/*.XISO; do [ -f "$f" ] && LIST="$LIST
$(readlink -f "$f")"; done
        done
    fi
    TMPL=$(mktemp)
    # one of each; an image named like the Map Pack goes after the others (the game disc comes first)
    printf '%s\n' "$LIST" | awk 'NF && !s[$0]++ { n = tolower($0); sub(/.*\//, "", n)
        if (n ~ /map[ _.-]*pack/) mp[++m] = $0; else print } END { for (i = 1; i <= m; i++) print mp[i] }' > "$TMPL"
    while IFS= read -r f; do
        case "$(dirname "$f")" in "$(readlink -f "$DIR")") continue ;; esac     # in the install folder already
        if [ -z "$G" ]; then G=$f; elif [ -z "$M" ]; then M=$f; elif [ -z "$V" ]; then V=$f; else continue; fi
        can_read "$f" || UNREAD=1
    done < "$TMPL"
    rm -f "$TMPL"
    if [ -n "$G$M$V" ]; then echo "Disc images for the first start: ${G:+$G }${M:+$M }${V:+$V}"; fi
    if [ $UNREAD = 1 ] && [ $SETUP = 0 ]; then
        echo "$USER_NAME cannot read a disc image where it is: setting up the game files now instead of at the start."
        SETUP=1
    fi
fi

# settings
if [ ! -f /etc/default/h2server ]; then
    mkdir -p /etc/default
    sed -e "s|^H2_DIR=.*|H2_DIR=$DIR|" -e "s|^H2_USER=.*|H2_USER=$USER_NAME|" "$SRC/service/h2server.default" > /etc/default/h2server
    chmod 600 /etc/default/h2server     # it may hold the web password
    echo "Wrote /etc/default/h2server."
else
    echo "Kept /etc/default/h2server (your settings)."
fi
# the folder, user, name and disc images of this run: set (replacing older ones), so a reinstall with other
# options uses them (DIR and USER_NAME are the kept install's unless --dir / --user were given)
[ -n "$NAME" ] && NAME_Q="\"$NAME\"" || NAME_Q=
for kv in "H2_DIR=$DIR" "H2_USER=$USER_NAME" "H2_SERVER_NAME=$NAME_Q" "H2_GAME_ISO=$G" "H2_MAPPACK_ISO=$M" "H2_VISTA_ISO=$V"; do
    k=${kv%%=*} v=${kv#*=}
    [ -n "$v" ] || continue
    sed -i "/^$k=/d" /etc/default/h2server
    case $k in H2_DIR|H2_USER|H2_SERVER_NAME) printf '%s=%s\n' "$k" "$v" ;; *) printf '%s="%s"\n' "$k" "$v" ;; esac \
        >> /etc/default/h2server
done

# --lcd: the Waveshare 1.3inch LCD HAT on a Raspberry Pi: SPI on, the user in the spi and gpio groups, H2_LCD=1
if [ $LCD = 1 ]; then
    CFG=/boot/firmware/config.txt; [ -f $CFG ] || CFG=/boot/config.txt
    if [ -f $CFG ] && ! grep -q '^dtparam=spi=on' $CFG; then
        printf '\n[all]\ndtparam=spi=on\n' >> $CFG
        echo "Turned SPI on in $CFG: reboot once for the screen."
    fi
    for g in spi gpio; do getent group $g >/dev/null && usermod -aG $g "$USER_NAME"; done
    if grep -q '^#\?H2_LCD=' /etc/default/h2server; then sed -i 's/^#\?H2_LCD=.*/H2_LCD=1/' /etc/default/h2server
    else echo "H2_LCD=1" >> /etc/default/h2server; fi
    echo "LCD HAT status screen on (H2_LCD=1 in /etc/default/h2server)."
    # the HAT's admin menu can reboot and power off the Pi (behind its PIN): the service has NoNewPrivileges, so
    # through logind; this rule lets the server's user do those two things only
    if [ -d /etc/polkit-1/rules.d ] || command -v pkaction >/dev/null 2>&1; then
        mkdir -p /etc/polkit-1/rules.d
        cat > /etc/polkit-1/rules.d/50-h2server-power.rules <<RULE
// Halo 2 Recomp server (install-service.sh --lcd): its LCD HAT menu may reboot and power off this machine.
polkit.addRule(function(action, subject) {
    if (subject.user == "$USER_NAME" &&
        (action.id == "org.freedesktop.login1.reboot" || action.id == "org.freedesktop.login1.reboot-multiple-sessions" ||
         action.id == "org.freedesktop.login1.power-off" || action.id == "org.freedesktop.login1.power-off-multiple-sessions"))
        return polkit.Result.YES;
});
RULE
        echo "The LCD HAT's admin menu may reboot and shut down the Pi (/etc/polkit-1/rules.d/50-h2server-power.rules)."
    fi
fi

# the firewall: System Link (UDP 30740-30747) and the web page (TCP 8080) in, when ufw or firewalld is on. A second
# copy on this PC (the game beside the server) takes the next free port from 30740 up, 8 at most, so all 8 are open
if [ $FIREWALL = 1 ]; then
    if command -v ufw >/dev/null && grep -q '^ENABLED=yes' /etc/ufw/ufw.conf 2>/dev/null; then
        ufw allow 30740:30747/udp comment 'Halo 2 Recomp System Link' >/dev/null && ufw allow 8080/tcp comment 'Halo 2 Recomp server web page' >/dev/null \
            && echo "Opened UDP 30740-30747 and TCP 8080 in ufw."
    elif command -v firewall-cmd >/dev/null && systemctl is-active --quiet firewalld 2>/dev/null; then
        firewall-cmd --permanent --add-port=30740-30747/udp >/dev/null && firewall-cmd --permanent --add-port=8080/tcp >/dev/null \
            && firewall-cmd --reload >/dev/null && echo "Opened UDP 30740-30747 and TCP 8080 in firewalld."
    fi
fi

# the game files now (and the Map Pack's maps), as the service's user, so a wrong or missing disc is told here and
# not later in the service's log. Exit status 3 at the end when they could not be set up (the service is installed
# anyway: it sets them up at its start once a disc image is there).
SETUP_RC=0
if [ $SETUP = 1 ] && { [ ! -f "$DIR/game_files/default.xbe" ] || [ ! -f "$DIR/data/mappack.txt" ]; }; then
    echo "Setting up the game files in $DIR from the disc image where it is (a few minutes)..."
    if [ $UNREAD = 1 ]; then
        # root reads the image where it is; the files it makes go to the service's user
        ( cd "$DIR" && env H2_DIR="$DIR" ${G:+"H2_GAME_ISO=$G"} ${M:+"H2_MAPPACK_ISO=$M"} ${V:+"H2_VISTA_ISO=$V"} \
              "$OPT/h2server" -setup ) 2>&1 \
            || SETUP_RC=$?
        chown -R "$USER_NAME:" "$DIR"
    else
        su -s /bin/sh -c 'cd "$0" || exit 1; export H2_DIR="$0"; [ -n "$1" ] && export H2_GAME_ISO="$1"
                          [ -n "$2" ] && export H2_MAPPACK_ISO="$2"; [ -n "$4" ] && export H2_VISTA_ISO="$4"
                          exec "$3/h2server" -setup' \
            "$USER_NAME" "$DIR" "$G" "$M" "$OPT" "$V" 2>&1 || SETUP_RC=$?
    fi
    if [ ! -f "$DIR/game_files/default.xbe" ]; then
        SETUP_RC=3
        echo "The game files are not set up: put your Halo 2 disc image (USA, Europe) beside this package or in $DIR"
        echo "(or name it with --iso) and run this again."
    fi
fi

# the service
if [ $INIT = systemd ]; then
    sed -e "s|^User=.*|User=$USER_NAME|" -e "s|^Group=.*|Group=$(id -gn "$USER_NAME")|" \
        -e "s|^Environment=H2_DIR=.*|Environment=H2_DIR=$DIR|" "$SRC/service/h2server.service" > /etc/systemd/system/h2server.service
    systemctl daemon-reload
    systemctl enable h2server >/dev/null 2>&1
    [ $START = 1 ] || [ $was_running = 1 ] && systemctl restart h2server
    echo "Installed the systemd service h2server (starts with the system)."
    echo "  systemctl status h2server    journalctl -u h2server -f    sudo -u $USER_NAME H2_DIR=$DIR h2server console"
else
    install -m 755 "$SRC/service/h2server.init" /etc/init.d/h2server
    if command -v update-rc.d >/dev/null; then update-rc.d h2server defaults >/dev/null
    elif command -v chkconfig >/dev/null; then chkconfig --add h2server
    elif command -v rc-update >/dev/null; then rc-update add h2server default
    else echo "No update-rc.d/chkconfig/rc-update: link /etc/init.d/h2server into your runlevels by hand."; fi
    [ $START = 1 ] || [ $was_running = 1 ] && /etc/init.d/h2server start
    echo "Installed the SysV init script /etc/init.d/h2server (starts with the system)."
    echo "  /etc/init.d/h2server status    tail -f $DIR/data/logs/service.log    sudo -u $USER_NAME H2_DIR=$DIR h2server console"
fi
# the LCD HAT's hub: with --lcd the Pi boots into it; without, Halo 2 leaves it (an earlier --lcd install)
if [ $LCD = 1 ]; then
    hub_install && echo "Screen: the Pi boots into the hub; pick \"Halo 2\" there (KEY1), \"Back to the hub\" in its menu."
elif [ -f /etc/lcd-hub.d/halo2.conf ]; then
    hub_unregister
fi
# the web page's addresses (the user, 2026-12-15): this machine's own, on the local network and on a VPN, as links
# a desktop terminal can click (plain http:// text, which those terminals underline)
PORT=$(sed -n 's/^[[:space:]]*H2_WEB_PORT=["]*\([0-9][0-9]*\).*/\1/p' /etc/default/h2server 2>/dev/null | tail -n 1)
: "${PORT:=8080}"
echo
echo "The server's web page (kick, ban, playlist, options; with no password yet, the first visit asks you to create one):"
if command -v ip >/dev/null 2>&1; then
    ADDRS=$(ip -4 -o addr show scope global 2>/dev/null | awk '{ sub(/\/.*/, "", $4); print $2, $4 }')
else
    ADDRS=$(hostname -I 2>/dev/null | tr ' ' '\n' | grep -E '^[0-9]+\.' | sed 's/^/- /')
fi
printf '%s\n' "$ADDRS" | while read -r ifc addr; do
    [ -n "$addr" ] || continue
    case "$ifc" in
        lo|docker*|br-*|veth*|virbr*|lxc*|lxd*|cni*|flannel*|podman*) continue ;;   # containers' own networks
        tailscale*) kind="VPN (Tailscale)" ;;
        wt*|netbird*) kind="VPN (NetBird)" ;;
        zt*) kind="VPN (ZeroTier)" ;;
        wg*) kind="VPN (WireGuard)" ;;
        tun*|tap*|ppp*|ham*) kind="VPN" ;;
        *) case "$addr" in 100.6[4-9].*|100.[7-9][0-9].*|100.1[01][0-9].*|100.12[0-7].*) kind="VPN" ;; *) kind="local network" ;; esac ;;
    esac
    printf '  %-28s %s\n' "http://$addr:$PORT/" "$kind"
done
[ -n "$ADDRS" ] || echo "  http://<this machine's address>:$PORT/"
[ $START = 1 ] || echo "  (once the service runs: it was installed with --no-start)"
# a Raspberry Pi with the LCD screen off: the HAT cannot be detected (no ID chip), so say how to turn it on
if grep -qa "Raspberry Pi" /proc/device-tree/model 2>/dev/null && ! grep -q '^H2_LCD=1' /etc/default/h2server 2>/dev/null; then
    echo
    echo "Waveshare 1.3inch LCD HAT fitted? Run this install again with --lcd to turn its screen on."
fi
exit $SETUP_RC
