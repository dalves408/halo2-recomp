#!/usr/bin/env python3
"""Halo 2 Recomp Setup for Linux: the window the AppImage opens when no game files are installed yet.

One AppImage is both Setup and the game (as NHL Hitz Pro's): opened from a folder that holds an installed game it
plays; opened anywhere else (or with --setup) it opens this window, which installs into a folder the player
chooses and puts a copy of the AppImage there. Everything the game writes stays in that folder.

Headless (no window, for scripts, SSH and servers):
    Halo2-Recomp-*.AppImage --install <folder> [--iso <Halo 2 disc>] [--mappack-iso <Map Pack disc>]
                            [--vista-iso <Halo 2 Vista disc>] [--no-menu]
Progress is printed as "[SETUP] NN% text" lines; exit 0 once the game files are ready.

The disc images are found the same way in every build (2026-12-15): the ones named with --iso / --mappack-iso
(H2_GAME_ISO / H2_MAPPACK_ISO), else any beside the AppImage, in the folder it was started from, or in the install
folder. Each is identified from its own file list (the importers check every file's hash when they copy).
A Halo 2 for Windows Vista disc image found the same way (or named with --vista-iso / H2_VISTA_ISO) gives Uplift and
District: halo2_vista builds them on this machine (installer/halo2_vista.cpp), optional like the Map Pack.
"""
import argparse
import configparser
import hashlib
import http.client
import json
import os
from pathlib import Path
import queue
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import zlib

ROOT = Path(__file__).resolve().parent                 # <AppDir>/usr/share/halo2-recomp
BIN = ROOT.parents[1] / 'bin'                           # <AppDir>/usr/bin: halo2, halo2_import, halo2_mappack
APPDIR = ROOT.parents[2]
IMAGE_NAME = 'Halo2-Recomp.AppImage'                    # the copy Setup puts in the install folder
DEFAULT_FOLDER = Path.home() / 'Games' / 'Halo 2 Recomp'
TITLE = 'Halo 2 Recomp Setup'
# The same Setup serves the server packages (2026-12-15): MODE 'server' is the server's AppImage (a folder of the
# player's own, the tray icon), 'service' the server package (h2server-linux-<arch>.tar.gz, a Raspberry Pi with
# a desktop): its window runs service/install-service.sh as root (/srv/halo2, starts with the system).
MODE = 'game'


def _service_dir():
    """The installed service's folder (an update keeps it; /etc/default/h2server is root's only, the unit is not)."""
    try:
        out = subprocess.run(['systemctl', 'show', '-p', 'Environment', 'h2server'], capture_output=True, text=True,
                             timeout=3).stdout
        m = re.search(r'H2_DIR=(\S+)', out)
        if m:
            return Path(m.group(1))
    except (OSError, subprocess.SubprocessError):
        pass
    return Path('/srv/halo2')


SERVICE_DIR = Path('/srv/halo2')


def set_mode(mode):
    global MODE, TITLE, IMAGE_NAME, DEFAULT_FOLDER
    MODE = mode
    if mode != 'game':
        TITLE = 'Halo 2 Server Setup'
        IMAGE_NAME = 'Halo2-Server.AppImage'
        DEFAULT_FOLDER = Path.home() / 'Games' / 'Halo 2 Server'
VERSION = (ROOT / 'version').read_text().strip() if (ROOT / 'version').is_file() else ''

# ---------------------------------------------------------------------------------------------------------------
# The supported discs: sizes and hashes from the Windows installer's manifests (no game data)
# ---------------------------------------------------------------------------------------------------------------
ENTRY = re.compile(r'\{ "([^"]+)", (\d+)ULL, \{([\d,]+)\}, (\d+) \}')


def _manifest(name):
    rows = []
    text = (ROOT / name).read_text()
    for path, size, digest, kind in ENTRY.findall(text):
        rows.append((path, int(size), bytes(int(v) for v in digest.split(',')).hex(), int(kind)))
    return text, rows


GAME_TEXT, GAME_FILES = _manifest('manifest.h')
_, PACK_FILES = _manifest('mappack_manifest.h')
# the discs of other regions (installer/regions.h, issue #63): {lang: (name, [the files that differ])}
REGION_TEXT, _rows = _manifest('regions.h')
REGIONS = {int(l): (n, [r for r in _rows if r[3] == int(l)])
           for l, _, n in re.findall(r'\{ (\d), "(\w\w)", "(\w+)" \}', REGION_TEXT)}
DISC_NAMES = 'USA, Europe; ' + '; '.join(n for n, _ in REGIONS.values())
DISC_XBE = (bytes(int(v) for v in re.search(r'DISC_XBE_SHA256\[32\] = \{([\d,]+)\}', GAME_TEXT).group(1).split(','))
            .hex(), int(re.search(r'DISC_XBE_SIZE (\d+)', GAME_TEXT).group(1)))
DISC_SETS = [({p: s for p, s, _, k in GAME_FILES if k == 0}, DISC_XBE[0])]
for _, _files in REGIONS.values():
    _own = {p: s for p, s, _, _ in _files}
    DISC_SETS.append(({p: _own.get(p, s) for p, s in DISC_SETS[0][0].items()},
                      next(d for p, _, d, _ in _files if p == 'default.xbe')))
TU_XBE = next((d, s) for p, s, d, k in GAME_FILES if p == 'default.xbe')
GAME_BYTES = sum(s for _, s, _, _ in GAME_FILES)
PACK_BYTES = sum(s for _, s, _, k in PACK_FILES if k == 0)


def _textures():
    """The hi-res texture pack this Setup installs (installer/texture_payload.iss, written by
    scripts/build_texture_pack.py; the same pinned parts the Windows Setup downloads). None when it is not bundled."""
    try:
        text = (ROOT / 'texture_payload.iss').read_text()
    except OSError:
        return None
    d = dict(re.findall(r'^#define (\w+) (.+)$', text, re.M))
    val = lambda k: d[k].strip().strip('"')
    parts = [dict(url=val('TextureURL%d' % i), sha256=val('TextureSHA256%d' % i).lower(),
                  bytes=int(val('TextureBytes%d' % i)), name=val('TextureURL%d' % i).rsplit('/', 1)[-1])
             for i in range(1, int(val('TexturePartCount')) + 1)]
    # The small update from one earlier revision (TexturePatchFrom): only the changed files and the new manifest
    patch = dict(url=val('TexturePatchURL'), sha256=val('TexturePatchSHA256').lower(),
                 bytes=int(val('TexturePatchBytes')), name=val('TexturePatchName'),
                 base=val('TextureBaseManifestSHA256').lower(), version=val('TexturePatchFrom')) \
        if 'TexturePatchURL' in d else None
    return dict(version=val('TextureVersion'), parts=parts, download=sum(p['bytes'] for p in parts),
                unpacked=int(val('TextureExtractedBytes')), manifest=val('TextureManifestSHA256').lower(),
                count=int(val('TextureFileCount')), patch=patch,
                older=[m.lower() for m in val('TextureOlderManifests').split(';') if m] if 'TextureOlderManifests' in d
                else [])


TEXTURES = _textures()
DISC_EXT = ('.iso', '.xiso')

SECTOR = 2048
MAGIC = b'MICROSOFT*XBOX*MEDIA'
BASES = (0, 0xFD90000, 0x18300000, 0x30600, 0xFD90)    # plain XISO, then the redump layouts' game partition


class Disc:
    """A disc image (Xbox file system) or a folder of its files, read only: its file list, case-insensitively."""

    def __init__(self, source):
        self.source = Path(source).expanduser().resolve(strict=True)
        self.index, self.stream = {}, None
        if self.source.is_dir():
            self.kind = 'folder'
            for p in self.source.rglob('*'):
                if p.is_file():
                    self.index[p.relative_to(self.source).as_posix().lower()] = (p, p.stat().st_size)
        elif self.source.is_file():
            self.kind = 'disc image'
            self.stream = self.source.open('rb')
            self.length = self.source.stat().st_size
            base = next((b for b in BASES if b + 32 * SECTOR + 28 <= self.length and
                         self.read(b + 32 * SECTOR, 20) == MAGIC), None)
            if base is None:
                self.close()
                raise ValueError(self.source.name + ' is not an Xbox disc image.')
            sector, size = struct.unpack('<II', self.read(base + 32 * SECTOR + 20, 8))
            self._walk(base, sector, size, '', 0, set())
        else:
            raise ValueError(str(self.source) + ' was not found.')

    def read(self, offset, size):
        if offset < 0 or offset + size > self.length:
            raise ValueError(self.source.name + ' is cut short or damaged.')
        self.stream.seek(offset)
        data = self.stream.read(size)
        if len(data) != size:
            raise ValueError(self.source.name + ' could not be read.')
        return data

    def _walk(self, base, sector, size, prefix, depth, seen):
        if depth > 32 or size > 16 * 1024 * 1024 or (sector, size) in seen:
            raise ValueError(self.source.name + ' has a damaged folder list.')
        seen.add((sector, size))
        if not size:
            return
        data = self.read(base + sector * SECTOR, size)
        pending, visited = [0], set()
        while pending:
            pos = pending.pop()
            if pos in visited or pos + 14 > size:
                continue
            visited.add(pos)
            left, right, sec, count, attrs, nlen = struct.unpack_from('<HHIIBB', data, pos)
            if left == 0xFFFF:
                continue
            name = data[pos + 14:pos + 14 + nlen].decode('ascii', 'replace')
            rel = prefix + name
            if attrs & 0x10:
                self._walk(base, sec, count, rel + '/', depth + 1, seen)
            else:
                self.index[rel.lower()] = (base + sec * SECTOR, count)
            pending.extend(link * 4 for link in (left, right) if link)

    def size(self, rel):
        entry = self.index.get(rel.lower())
        return entry[1] if entry else None

    def sha256(self, rel):
        where, size = self.index[rel.lower()]
        if self.stream:
            return hashlib.sha256(self.read(where, size)).hexdigest()
        return hashlib.sha256(where.read_bytes()).hexdigest()

    def close(self):
        if self.stream:
            self.stream.close()
            self.stream = None


def identify(source, thorough=False):
    """'game', 'game-region' (another region's disc), 'mappack' or None for a disc image or folder. thorough: also hash default.xbe (the exact release)."""
    try:
        disc = Disc(source)
    except (OSError, ValueError):
        return None
    try:
        if all(disc.size(p) == s for p, s, _, k in PACK_FILES if k == 0):
            return 'mappack'
        if disc.size('default.xbe'):
            for i, (files, xbe) in enumerate(DISC_SETS):
                if all(disc.size(p) == s for p, s in files.items()):
                    if not thorough or disc.sha256('default.xbe') in (xbe, TU_XBE[0]):
                        return 'game-region' if i else 'game'
        return None
    except (OSError, ValueError):
        return None
    finally:
        disc.close()


def check_game(source, report=lambda text: None):
    report('Reading ' + Path(source).name + '...')
    try:
        disc = Disc(source)
    except OSError as exc:
        raise ValueError(str(exc)) from exc
    try:
        if not disc.size('default.xbe'):
            raise ValueError(Path(source).name + ' is not the Halo 2 disc: it has no default.xbe.')
        report('Checking the game files on it...')
        missing, xbe = min((([p for p, s in files.items() if disc.size(p) != s], x) for files, x in DISC_SETS),
                           key=lambda m: len(m[0]))
        if missing:
            raise ValueError(Path(source).name + ' is not a Halo 2 disc (' + DISC_NAMES + ') this build supports, or it is '
                             'incomplete. Missing or different: ' + ', '.join(missing[:3]) + ('...' if len(missing) > 3 else ''))
        if disc.sha256('default.xbe') not in (xbe, TU_XBE[0]):
            raise ValueError('The game program on ' + Path(source).name + ' is not the Halo 2 (' + DISC_NAMES + ') release '
                             'this build supports.')
        return disc.kind
    finally:
        disc.close()


def check_pack(source, report=lambda text: None):
    report('Reading ' + Path(source).name + '...')
    try:
        disc = Disc(source)
    except OSError as exc:
        raise ValueError(str(exc)) from exc
    try:
        missing = [p for p, s, _, k in PACK_FILES if k == 0 and disc.size(p) != s]
        if missing:
            raise ValueError(Path(source).name + ' is not the Halo 2 Multiplayer Map Pack disc, or it is incomplete.')
        return disc.kind
    finally:
        disc.close()


def running_image():
    image = os.environ.get('APPIMAGE')
    return Path(image).resolve() if image and Path(image).is_file() else None


def portable_folder():
    """The AppImage standard's portable folder, <AppImage>.home beside it, when it is there (issue #108): the game goes
    straight into it. A game already installed beside the AppImage stays where it is (AppRun does the same)."""
    image = os.environ.get('APPIMAGE')
    if MODE != 'game' or not image or not Path(image).is_file() or not Path(image + '.home').is_dir():
        return None
    home = Path(image + '.home').resolve()
    return home if installed_game(home) or not installed_game(Path(image).resolve().parent) else None


def runs_here(dest):
    """This AppImage plays the game in dest: it is in that folder, or dest is its portable folder. No copy is needed."""
    image = running_image()
    return bool(image) and Path(dest).resolve() in (image.parent, portable_folder())


def disc_folders(dest=None):
    """Where disc images are looked for: beside the AppImage, the folder it was started from, the install folder."""
    out = []
    image = running_image()
    pkg = ROOT.parent if MODE == 'service' else None      # the unpacked server package (setup.py is in service/)
    for d in (image.parent if image else None, pkg, os.environ.get('OWD'), os.getcwd(), dest):
        if d and Path(d).is_dir() and Path(d).resolve() not in out:
            out.append(Path(d).resolve())
    return out


def find_discs(dest=None):
    """(game, mappack): the named images first, else the first of each kind found in disc_folders()."""
    game = os.environ.get('H2_GAME_ISO') or None
    pack = os.environ.get('H2_MAPPACK_ISO') or None
    if game and pack:
        return game, pack
    region = None               # another region's disc: only when the USA/Europe one is not there
    for folder in disc_folders(dest):
        try:
            names = sorted(p for p in folder.iterdir() if p.is_file() and p.suffix.lower() in DISC_EXT)
        except OSError:
            continue
        for p in names:
            if str(p) in (game, pack):
                continue
            kind = identify(p)
            if kind == 'game' and not game:
                game = str(p)
            elif kind == 'game-region':
                region = region or str(p)
            elif kind == 'mappack' and not pack:
                pack = str(p)
    return game or region, pack


def host_env():
    """The environment for programs outside Setup (the game, dialogs, the desktop): without the bundled Python's."""
    env = dict(os.environ)
    for key in ('PYTHONHOME', 'PYTHONNOUSERSITE', 'PYTHONDONTWRITEBYTECODE', 'PYTHONPATH', 'TCL_LIBRARY',
                'TK_LIBRARY', 'LD_PRELOAD'):
        env.pop(key, None)
    original = env.pop('H2_ORIG_LD_LIBRARY_PATH', None)
    if original:
        env['LD_LIBRARY_PATH'] = original
    else:
        env.pop('LD_LIBRARY_PATH', None)
    return env


# ---------------------------------------------------------------------------------------------------------------
# Installing
# ---------------------------------------------------------------------------------------------------------------
def installed_game(dest):
    xbe = Path(dest) / 'game_files' / 'default.xbe'
    try:
        return xbe.is_file() and xbe.stat().st_size == TU_XBE[1]
    except OSError:
        return False


def installed_pack(dest):
    return (Path(dest) / 'data' / 'mappack.txt').is_file()


VISTA_PACKAGE = Path('data') / 'TDATA' / '4d530064' / '$c' / '4d530064000000a0'


def installed_vista(dest):
    # Those version 1.2.4 made are built again (src/vista_maps.h: the SHA-1 of Uplift in the package's header)
    try:
        meta = (Path(dest) / VISTA_PACKAGE / 'ContentMeta.xbx').read_bytes()
    except OSError:
        return False
    return meta[0x2EC:0x300].hex() != 'f6e981e73a3e02a6e12864c3fda6dc763233d99c'


def is_vista_image(path):
    """A PC DVD image (ISO 9660 at sector 16, no Xbox file system): perhaps Halo 2 for Windows Vista. halo2_vista
    itself checks its map files (exit 3: not that disc)."""
    try:
        with open(path, 'rb') as f:
            f.seek(16 * SECTOR + 1)
            if f.read(5) != b'CD001':
                return False
            for base in BASES:
                f.seek(base + 32 * SECTOR)
                if f.read(20) == MAGIC:
                    return False
        return True
    except OSError:
        return False


def find_vista(dest=None, near=()):
    """The Vista disc image: the named one, else the first PC DVD image beside the AppImage, the other discs or in
    the install folder (None: none, and the Vista maps are skipped)."""
    named = os.environ.get('H2_VISTA_ISO')
    if named:
        return named
    folders = disc_folders(dest) + [Path(p).resolve().parent for p in near if p and Path(p).is_file()]
    seen = set()
    for folder in folders:
        if folder in seen:
            continue
        seen.add(folder)
        try:
            names = sorted(p for p in folder.iterdir() if p.is_file() and p.suffix.lower() == '.iso')
        except OSError:
            continue
        for p in names:
            if is_vista_image(p):
                return str(p)
    return None


def own_entry(name):
    """Files that may already be in a folder Setup installs into directly."""
    low = name.lower()
    return low.endswith('.appimage') or low.endswith(DISC_EXT) or low.endswith('.zsync') or name in (
        'game_files', 'data', 'env.txt', 'settings.txt', 'shader_keys.bin', 'shader_vs_pack.bin', 'shader-cache', 'Voices',
        'textures', 'textures.new') or name.startswith('textures.previous-') or re.fullmatch(r'texture-\d+\.bin', low)


def usable_as_is(dest):
    dest = Path(dest)
    if not dest.exists():
        return True
    if not dest.is_dir():
        return False
    if runs_here(dest):
        return True
    return installed_game(dest) or all(own_entry(e.name) for e in dest.iterdir())


def check_destination(dest):
    dest = Path(dest)
    if not dest.is_absolute():
        raise ValueError('Choose a full folder path (starting with /).')
    if dest.exists() and not dest.is_dir():
        raise ValueError('That is a file, not a folder. Choose a folder for the game.')
    if not usable_as_is(dest):
        others = sorted(e.name for e in dest.iterdir() if not own_entry(e.name))
        raise ValueError('This folder already holds other files (' + ', '.join(others[:4]) +
                         (', ...' if len(others) > 4 else '') + ').\n\nChoose an empty folder, the folder this '
                         'AppImage is in, or a Halo 2 Recomp folder.')
    probe = dest
    while not probe.exists():
        probe = probe.parent
    if not os.access(probe, os.W_OK):
        raise ValueError('Setup cannot write to ' + str(probe) + '. Choose a folder of your own.')


def textures_installed(dest):
    """The current pack is in dest/textures: its manifest has the pinned SHA-256 and every file it lists is there at
    its size (the Windows Setup's TextureInstalledPackCurrent)."""
    if not TEXTURES:
        return False
    folder = Path(dest) / 'textures'
    manifest = folder / 'manifest.txt'
    try:
        if hashlib.sha256(manifest.read_bytes()).hexdigest() != TEXTURES['manifest']:
            return False
        lines = manifest.read_text(encoding='utf-8').splitlines()
        if len(lines) != TEXTURES['count']:
            return False
        for line in lines:
            _, size, rel = line.split(' ', 2)
            if (folder / rel).stat().st_size != int(size):
                return False
        return True
    except (OSError, ValueError):
        return False


def textures_patchable(dest):
    """The revision the small update starts from is in dest/textures (its manifest), so only the update is
    downloaded. An update that stopped half way leaves that manifest (it is written last), so it is redone."""
    patch = TEXTURES and TEXTURES.get('patch')
    if not patch:
        return False
    try:
        m = hashlib.sha256((Path(dest) / 'textures' / 'manifest.txt').read_bytes()).hexdigest()
    except OSError:
        return False
    return m == patch['base']


def textures_older(dest):
    """An earlier official pack is in dest/textures (it is replaced: its textures have wrong transparency)."""
    try:
        m = hashlib.sha256((Path(dest) / 'textures' / 'manifest.txt').read_bytes()).hexdigest()
    except OSError:
        return False
    return bool(TEXTURES) and m in TEXTURES['older']


def _ssl_context():
    """HTTPS with the system's certificates wherever this distribution keeps them."""
    import ssl
    ctx = ssl.create_default_context()
    for f in ('/etc/ssl/certs/ca-certificates.crt', '/etc/pki/tls/certs/ca-bundle.crt', '/etc/ssl/cert.pem',
              '/etc/ssl/ca-bundle.pem', '/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem'):
        if os.path.isfile(f):
            try:
                ctx.load_verify_locations(f)
                break
            except (OSError, ssl.SSLError):
                pass
    return ctx


def free_space(dest):
    probe = Path(dest)
    while not probe.exists():
        probe = probe.parent
    return shutil.disk_usage(probe).free


class Installer:
    def __init__(self):
        self.proc = None
        self.stopped = False
        self.log_file = None

    def log(self, text):
        if self.log_file:
            self.log_file.write(text.rstrip('\n') + '\n')
            self.log_file.flush()

    def stop(self):
        self.stopped = True
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()

    def _run(self, argv, on_line):
        """Runs an importer; returns (exit status, its ERROR text)."""
        self.log('$ ' + ' '.join(argv))
        err = ''
        self.proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                     errors='replace', env=host_env())
        for line in self.proc.stdout:
            line = line.rstrip('\r\n')
            self.log(line)
            if line.startswith('ERROR '):
                err = line[6:]
            on_line(line)
        code = self.proc.wait()
        self.proc = None
        self.log('exit status %d' % code)
        if self.stopped:
            raise InterruptedError('Setup was stopped.')
        return code, err

    # ---- the hi-res texture pack: as NHL Hitz Pro's Linux Setup (parts beside Setup, else a resumable download into
    # data/Downloads/<sha256>/, each part checked against its pinned SHA-256), unpacked by halo2_texunpack (no system
    # 7-Zip needed), the pack checked against its pinned manifest before it becomes textures/ ----
    def _verify_part(self, path, part, report, lo, hi):
        if path.stat().st_size != part['bytes']:
            return False
        h, done, last = hashlib.sha256(), 0, 0.0
        with path.open('rb') as f:
            while True:
                if self.stopped:
                    raise InterruptedError('Setup was stopped. Run it again to go on where it stopped.')
                block = f.read(4 << 20)
                if not block:
                    break
                h.update(block)
                done += len(block)
                if time.monotonic() - last > 0.25:
                    last = time.monotonic()
                    report(lo + (hi - lo) * done / part['bytes'], 'Checking %s - %d%%' % (part['name'],
                                                                                       100 * done // part['bytes']))
        return h.hexdigest() == part['sha256']

    def _delta_part(self, part, image, cache, report, lo, hi):
        """An update of the AppImage image: the blocks that did not change are taken from it (halo2_delta, with the
        .zsync released beside every AppImage), only the others are downloaded (issue #98). Leaves the file where
        _download_part finds it, which checks its SHA-256. False: nothing gained, or no .zsync: download it whole."""
        folder = cache / part['sha256']
        folder.mkdir(parents=True, exist_ok=True)
        if (folder / part['name']).is_file() or (folder / (part['name'] + '.part')).exists():
            return False            # already here, or a whole download to go on with
        headers = {'User-Agent': 'Halo2-Recomp-Linux-Setup', 'Accept-Encoding': 'identity'}
        blocks, new = folder / (part['name'] + '.zsync'), folder / (part['name'] + '.delta')
        conn = None
        try:
            with urllib.request.urlopen(urllib.request.Request(part['url'] + '.zsync', headers=headers), timeout=15,
                                        context=_ssl_context()) as response:
                blocks.write_bytes(response.read(8 << 20))
            need, have = [], [0, 0]

            def line_in(line):
                w = line.split()
                if w[:1] == ['NEED']:
                    a, b = int(w[1]), int(w[2])
                    if need and a - need[-1][1] <= 65536:       # a short stretch between two: one request for both
                        need[-1][1] = b
                    else:
                        need.append([a, b])
                elif w[:1] == ['HAVE']:
                    have[:] = int(w[1]), int(w[2])
            code, err = self._run([str(BIN / 'halo2_delta'), str(image), str(blocks), str(new)], line_in)
            total = sum(b - a for a, b in need)
            if code or have[1] != part['bytes']:
                raise ValueError(err or 'the block list does not fit')
            if total > part['bytes'] * 0.9 or len(need) > 200:
                self.log('update: too little of the old version can be used (%d of %d bytes to download)' % (
                    total, part['bytes']))
                return False
            self.log('update: %d of %d bytes to download, in %d parts' % (total, part['bytes'], len(need)))
            url, done, last, start = part['url'], 0, 0.0, time.monotonic()
            with new.open('r+b') as out:
                out.truncate(part['bytes'])
                for a, b in need:
                    for _ in range(6):          # GitHub sends each download on to its file server: then straight there
                        where = urllib.parse.urlsplit(url)
                        if where.scheme != 'https':
                            raise ValueError('not a secure address')
                        if conn is None:
                            conn = http.client.HTTPSConnection(where.netloc, timeout=30, context=_ssl_context())
                        conn.request('GET', where.path + ('?' + where.query if where.query else ''),
                                     headers=dict(headers, Range='bytes=%d-%d' % (a, b - 1)))
                        response = conn.getresponse()
                        if response.status not in (301, 302, 303, 307, 308):
                            break
                        url = urllib.parse.urljoin(url, response.getheader('Location') or '')
                        conn.close()
                        conn = None
                    if response.status != 206 or response.getheader('Content-Range', '') != 'bytes %d-%d/%d' % (
                            a, b - 1, part['bytes']):
                        raise ValueError('the server answered with the wrong part (%d)' % response.status)
                    out.seek(a)
                    while a < b:
                        if self.stopped:
                            raise InterruptedError('stopped')
                        block = response.read(min(256 * 1024, b - a))
                        if not block:
                            raise ValueError('the connection ended early')
                        out.write(block)
                        a += len(block)
                        done += len(block)
                        now = time.monotonic()
                        if now - last > 0.25 or done == total:
                            last = now
                            report(lo + (hi - lo - 1) * done / total, 'Downloading %s: %.0f of %.0f MB (%.1f MB/s)' % (
                                part['name'], done / 1e6, total / 1e6, done / max(0.001, now - start) / 1e6))
            if not self._verify_part(new, part, lambda *_: None, 0, 1):
                raise ValueError('the finished file failed its check')
            new.replace(folder / part['name'])
            return True
        except InterruptedError:
            raise
        except Exception as e:      # noqa: BLE001 (any trouble: the whole file is downloaded instead)
            self.log('update: not by its changed parts (%s): downloading all of it' % (e or type(e).__name__))
            return False
        finally:
            if conn is not None:
                conn.close()
            for f in (blocks, new):
                f.unlink(missing_ok=True)

    def _download_part(self, part, cache, report, lo, hi):
        folder = cache / part['sha256']
        folder.mkdir(parents=True, exist_ok=True)
        complete, partial = folder / part['name'], folder / (part['name'] + '.part')
        if complete.is_file():
            if self._verify_part(complete, part, report, lo, lo + 1):
                return complete
            complete.unlink()
        count = partial.stat().st_size if partial.exists() else 0
        if count > part['bytes']:
            partial.unlink()
            count = 0
        if count < part['bytes']:
            headers = {'User-Agent': 'Halo2-Recomp-Linux-Setup', 'Accept-Encoding': 'identity'}
            if count:
                headers['Range'] = 'bytes=%d-' % count
            self.log('download %s from byte %d' % (part['url'], count))
            response = urllib.request.urlopen(urllib.request.Request(part['url'], headers=headers), timeout=30,
                                              context=_ssl_context())
            with response:
                if response.status == 200:
                    count = 0
                elif response.status != 206 or not re.fullmatch(r'bytes %d-%d/%d' % (count, part['bytes'] - 1,
                                                                                    part['bytes']),
                                                                 response.headers.get('Content-Range', '')):
                    raise ValueError('The download server answered with the wrong part of the file.')
                start_count, start, last = count, time.monotonic(), 0.0
                with partial.open('ab' if count else 'wb') as out:
                    while True:
                        if self.stopped:
                            raise InterruptedError('Setup was stopped. Run it again to go on with the download.')
                        block = response.read(256 * 1024)
                        if not block:
                            break
                        if count + len(block) > part['bytes']:
                            raise ValueError('The download server sent more than the file holds.')
                        out.write(block)
                        count += len(block)
                        now = time.monotonic()
                        if now - last > 0.25 or count == part['bytes']:
                            last = now
                            speed = (count - start_count) / max(0.001, now - start)
                            unit, div = ('GB', 1e9) if part['bytes'] >= 1e9 else ('MB', 1e6)
                            report(lo + (hi - lo - 1) * count / part['bytes'],
                                   'Downloading %s: %.*f of %.*f %s (%.1f MB/s)' % (
                                       part['name'], 2 if div == 1e9 else 0, count / div, 2 if div == 1e9 else 0,
                                       part['bytes'] / div, unit, speed / 1e6))
        if not self._verify_part(partial, part, report, hi - 1, hi):
            partial.unlink()
            raise ValueError(part['name'] + ' did not download correctly (its check failed). Run Setup again to '
                                            'download it again.')
        partial.replace(complete)
        return complete

    def _patch_textures(self, dest, report, lo, hi):
        """The small update over the earlier revision in dest/textures (textures_patchable): download it (or the
        copy beside the AppImage), unpack it aside, check every file in it against the new manifest (pinned), then
        move them in, the manifest last."""
        patch = TEXTURES['patch']
        here = running_image().parent if running_image() else None
        local = here / patch['name'] if here else None
        if local and local.is_file() and self._verify_part(local, patch, report, lo, lo + 2):
            archive, keep = local, True
        else:
            archive, keep = self._download_part(patch, dest / 'data' / 'Downloads', report, lo, lo + (hi - lo) * 0.6), \
                False
        stage = dest / 'textures.patch'
        if stage.exists():
            shutil.rmtree(stage)
        stage.mkdir(parents=True)
        report(lo + (hi - lo) * 0.7, 'Unpacking ' + patch['name'])
        code, err = self._run([str(BIN / 'halo2_texunpack'), str(archive), str(stage)], lambda line: None)
        if code:
            raise ValueError('The texture update could not be unpacked: ' + (err or 'the unpacker failed'))
        new = stage / 'textures'
        text = (new / 'manifest.txt').read_bytes()
        if hashlib.sha256(text).hexdigest() != TEXTURES['manifest']:
            raise ValueError('The texture update failed its check (its manifest).')
        listed = {}
        for line in text.decode('utf-8').splitlines():
            h, n, rel = line.split(' ', 2)
            listed[rel.lower()] = (h, int(n))
        moves = []
        for f in sorted(new.rglob('*')):
            if not f.is_file():
                continue
            rel = f.relative_to(new).as_posix()
            if rel in ('manifest.txt', 'README.txt'):
                continue
            want = listed.get(rel.lower())
            if not want or f.stat().st_size != want[1] or hashlib.sha256(f.read_bytes()).hexdigest() != want[0]:
                raise ValueError('The texture update failed its check (%s).' % rel)
            moves.append(rel)
        report(lo + (hi - lo) * 0.85, 'Unpacking: replacing %d textures' % len(moves))
        folder = dest / 'textures'
        for rel in moves + ['README.txt', 'manifest.txt']:
            if self.stopped:
                raise InterruptedError('Setup was stopped. Run it again to finish the update.')
            src = new / rel
            if src.is_file():
                (folder / rel).parent.mkdir(parents=True, exist_ok=True)
                os.replace(src, folder / rel)
        shutil.rmtree(stage, ignore_errors=True)
        if not keep:
            archive.unlink()
            try:
                archive.parent.rmdir()
                (dest / 'data' / 'Downloads').rmdir()
            except OSError:
                pass
        if not textures_installed(dest):
            raise ValueError('The updated texture pack failed its check.')
        self.log('texture update %s -> %s applied (%d files)' % (patch['version'], TEXTURES['version'], len(moves)))

    def install_textures(self, dest, report, lo, hi):
        """Downloads, checks and unpacks the pack into dest/textures. Raises on failure (the caller warns). The
        earlier revision the small update starts from gets only that update."""
        if textures_patchable(dest):
            return self._patch_textures(dest, report, lo, hi)
        parts = TEXTURES['parts']
        here = running_image().parent if running_image() else None
        cache = dest / 'data' / 'Downloads'
        stage = dest / 'textures.new'
        if stage.exists():
            shutil.rmtree(stage)
        stage.mkdir(parents=True)
        span = (hi - lo) / len(parts)
        for i, part in enumerate(parts):
            a = lo + i * span
            local = here / part['name'] if here else None
            if local and local.is_file() and self._verify_part(local, part, report, a, a + span * 0.1):
                archive, keep = local, True
            else:
                archive, keep = self._download_part(part, cache, report, a, a + span * 0.6), False
            b = a + span * 0.6

            def unpack_line(line, part=part, b=b):
                m = re.match(r'PROGRESS (\d+) (\d+)', line)
                if m and int(m.group(2)):
                    report(b + span * 0.4 * int(m.group(1)) / int(m.group(2)),
                           'Unpacking %s (%d of %d)' % (part['name'], i + 1, len(parts)))
            code, err = self._run([str(BIN / 'halo2_texunpack'), str(archive), str(stage)], unpack_line)
            if code:
                raise ValueError('The texture pack could not be unpacked: ' + (err or 'the unpacker failed'))
            if not keep:
                archive.unlink()     # room for the next part; the pack itself is checked below
        if not textures_installed(stage):
            raise ValueError('The unpacked texture pack failed its check.')
        old = dest / 'textures'
        if old.exists():
            if textures_older(dest) or (old / 'manifest.txt').is_file() and textures_installed(dest):
                shutil.rmtree(old)
            else:       # a folder of the player's own: kept aside, never deleted
                old.rename(dest / ('textures.previous-%d' % os.getpid()))
        (stage / 'textures').rename(old)
        shutil.rmtree(stage, ignore_errors=True)
        try:
            cache.rmdir()
        except OSError:
            pass

    def install(self, dest, game, pack, menu, report, name='', steam=False, desktop=False, textures=False):
        """game / pack: the sources to import, or None to keep what is installed / skip. textures: install the hi-res
        texture pack (unless the current one is there). Returns warnings."""
        dest = Path(dest).expanduser().resolve()
        check_destination(dest)
        textures = bool(textures and TEXTURES and MODE == 'game' and not textures_installed(dest))
        full = report
        if textures:        # the game files and Map Pack take the first half of the bar, the textures the rest
            report = lambda pct, text: full(None if pct is None else pct * 0.45, text)
        need = (GAME_BYTES if game else 0) + (PACK_BYTES if pack else 0) + 340_000_000
        tex_need = TEXTURES['unpacked'] + max(p['bytes'] for p in TEXTURES['parts']) if textures else 0
        if free_space(dest) < need:
            raise ValueError('At least %.1f GB of free space is needed in %s.' % (need / 1e9, dest))
        skipped = ''
        if textures and free_space(dest) < need + tex_need:
            # room for the game but not the pack: the game is installed without it (2026-12-18, the user)
            textures, report = False, full
            skipped = ('The hi-res texture pack was not installed: it needs %.1f GB more free space in %s. The game '
                       'works without it; free some space and run Setup again to add it.' % (tex_need / 1e9, dest))
        (dest / 'data' / 'logs').mkdir(parents=True, exist_ok=True)
        log_path = dest / 'data' / 'logs' / time.strftime('setup-%Y%m%d-%H%M%S.log')
        self.log_file = log_path.open('w', encoding='utf-8')
        self.log('Halo 2 Recomp Setup %s: %s' % (VERSION, dest))
        warnings = [skipped] if skipped else []
        if skipped:
            self.log('textures: skipped, not enough free space')
        try:
            if game:
                had = (dest / 'game_files').exists()

                def game_line(line):
                    m = re.match(r'progress ([\d.]+) ?(.*)', line)
                    if m:
                        report(2 + float(m.group(1)) * 80, m.group(2) or 'Setting up the game files...')
                report(1, 'Setting up the game files from ' + Path(game).name + '...')
                try:
                    code, err = self._run([str(BIN / 'halo2_import'), '--prepare', str(game),
                                           str(dest / 'game_files')], game_line)
                except BaseException:
                    if not had:
                        shutil.rmtree(dest / 'game_files', ignore_errors=True)
                    raise
                if code:
                    if not had:
                        shutil.rmtree(dest / 'game_files', ignore_errors=True)
                    if code in (3, 4):
                        raise ValueError(Path(game).name + ' is not a supported Halo 2 disc (' + DISC_NAMES + ').')
                    raise ValueError('The game files could not be set up: ' + (err or 'the importer failed') +
                                     '\n\nThe log: ' + str(log_path))
            if pack:
                def pack_line(line):
                    m = re.match(r'PROGRESS (\d+) (\d+)', line)
                    if m and int(m.group(2)):
                        report(83 + int(m.group(1)) / int(m.group(2)) * 12, 'Adding the Map Pack maps...')
                report(83, 'Adding the Map Pack maps from ' + Path(pack).name + '...')
                code, err = self._run([str(BIN / 'halo2_mappack'), str(pack), str(dest / 'data')], pack_line)
                if code:
                    warnings.append('The Map Pack maps could not be added' +
                                    (' (' + Path(pack).name + ' is not the Map Pack disc)' if code in (3, 4)
                                     else ': ' + (err or 'the importer failed')) +
                                    '. The game works without them; run Setup again to add them.')
            vista = None if installed_vista(dest) else find_vista(dest, (game, pack))
            if vista and (BIN / 'halo2_vista').is_file():
                def vista_line(line):
                    m = re.match(r'PROGRESS (\d+) (\d+)', line)
                    if m and int(m.group(2)):
                        report(95 + int(m.group(1)) / int(m.group(2)) * 1, 'Building Uplift and District...')
                report(95, 'Building Uplift and District from ' + Path(vista).name + '...')
                code, err = self._run([str(BIN / 'halo2_vista'), str(vista), str(dest / 'game_files' / 'maps'),
                                       str(dest / 'data')], vista_line)
                if code == 0:
                    self.log('Halo 2 Vista maps built from ' + str(vista))
                elif code not in (2, 3):        # 2, 3: not the Vista disc (another PC DVD): quietly none
                    warnings.append('Uplift and District could not be built from ' + Path(vista).name + ': ' +
                                    (err or 'the converter failed') + '. The game works without them.')
            report = full
            if textures:
                try:
                    self.install_textures(dest, report, 46, 95)
                    self.log('hi-res texture pack revision %s installed' % TEXTURES['version'])
                except (OSError, ValueError) as exc:
                    self.log('textures: ' + str(exc))
                    shutil.rmtree(dest / 'textures.new', ignore_errors=True)    # an installed pack is kept
                    warnings.append('The hi-res texture pack could not be installed: ' + str(exc) + ' The game '
                                    'works without it; run Setup again to try again (a download goes on where it '
                                    'stopped).')
            report(96, 'Copying the program...')
            program = self.place_program(dest)
            if MODE == 'server':
                if name:        # the server's name for its first start (AppRun exports it as H2_SERVER_NAME)
                    (dest / 'data' / 'server_name.txt').write_text(name + '\n')
                cfg = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'halo2-server'
                cfg.mkdir(parents=True, exist_ok=True)       # the older AppImages' pointer to the install folder
                (cfg / 'install-dir').write_text(str(dest) + '\n')
            for name in ('shader_keys.bin', 'shader_vs_pack.bin'):     # the renderer's starter lists
                src = ROOT / name
                if src.is_file():
                    shutil.copyfile(src, dest / name)
            if menu and program:
                report(98, 'Adding it to the application menu...')
                try:
                    make_menu_entry(program)
                    if desktop and MODE == 'game':
                        make_desktop_icon(program)
                except OSError as exc:
                    warnings.append('The application menu entry could not be made: ' + str(exc))
            if steam and program and MODE == 'game':
                report(99, 'Adding Halo 2 to Steam...')
                try:
                    count, note = add_to_steam(program, dest, lambda text: report(99, text))
                    self.log('added to Steam for %d account(s)' % count)
                    if note:
                        warnings.append(note)
                except (OSError, ValueError, IndexError, struct.error) as exc:
                    warnings.append('Halo 2 could not be added to Steam: ' + str(exc))
            report(100, 'The server is ready.' if MODE == 'server' else 'Halo 2 is ready.')
            for w in warnings:
                self.log('warning: ' + w)
            return warnings
        except (OSError, ValueError, InterruptedError) as exc:
            self.log('stopped: ' + str(exc))
            raise
        finally:
            if self.log_file:
                self.log_file.close()
                self.log_file = None

    @staticmethod
    def place_program(dest):
        """The AppImage that runs the installed game: this one when it is already in the folder, else a copy."""
        image = running_image()
        if not image:
            return None
        if runs_here(dest):
            return image
        target = dest / IMAGE_NAME
        tmp = dest / (IMAGE_NAME + '.part')
        shutil.copyfile(image, tmp)
        tmp.chmod(0o755)
        tmp.replace(target)
        return target


def make_menu_entry(program):
    data = Path(os.environ.get('XDG_DATA_HOME') or Path.home() / '.local/share')
    apps, icons = data / 'applications', data / 'icons/hicolor/256x256/apps'
    apps.mkdir(parents=True, exist_ok=True)
    icons.mkdir(parents=True, exist_ok=True)
    key = 'halo2-server' if MODE == 'server' else 'halo2-recomp'
    icon = APPDIR / (key + '.png')
    if icon.is_file():
        shutil.copyfile(icon, icons / (key + '.png'))
    exe = str(program)
    for ch in ('\\', '"', '`', '$'):            # a quoted Exec argument (freedesktop desktop entry rules)
        exe = exe.replace(ch, '\\' + ch)
    exe = exe.replace('%', '%%')
    entry = '[Desktop Entry]\nType=Application\nName=%s\nComment=%s\nExec="%s"%s\nIcon=' + key + \
            '\nTerminal=%s\nCategories=Game;\n'
    if MODE == 'server':        # as the server AppImage's own entries: the tray, and the terminal console
        (apps / 'halo2-server.desktop').write_text(
            entry % ('Halo 2 Server', 'Halo 2 Recomp System Link server', exe, '', 'false'))
        (apps / 'halo2-server-terminal.desktop').write_text(
            entry % ('Halo 2 Server (Terminal)', 'Halo 2 Recomp System Link server in a terminal', exe, ' -cli', 'true'))
    else:
        (apps / 'halo2-recomp.desktop').write_text(entry % ('Halo 2', 'Halo 2 Recomp', exe, '', 'false'))
        # Halo 2 Settings (settings_app.py): the application menu only, never Steam (the user, 2026-12-22)
        (apps / 'halo2-recomp-settings.desktop').write_text(
            entry % ('Halo 2 Settings', "Halo 2 Recomp's settings, controls and discs", exe, ' --settings', 'false'))
    if shutil.which('update-desktop-database'):
        subprocess.run(['update-desktop-database', str(apps)], env=host_env(),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# ---------------------------------------------------------------------------------------------------------------
# Steam Deck (2026-12-15): Desktop Mode gets the menu entry and a desktop icon; Game Mode (handheld) gets Halo 2 in
# Steam's library as a non-Steam game (userdata/<user>/config/shortcuts.vdf, binary VDF) with its artwork
# (config/grid/<id>p.png, <id>.png, <id>_hero.png, <id>_icon.png). Steam reads that file at its start and writes
# it back at its exit, so Setup closes Steam first and starts it again afterwards (Desktop Mode only).
# ---------------------------------------------------------------------------------------------------------------
def is_steam_deck():
    try:
        if re.search(r'^ID=["\']?steamos', Path('/etc/os-release').read_text(errors='ignore'), re.M):
            return True
    except OSError:
        pass
    try:
        return Path('/sys/devices/virtual/dmi/id/board_vendor').read_text().strip() == 'Valve'
    except OSError:
        return False


def steam_users():
    """Each Steam account's folder (userdata/<id>) of each Steam install: native, the ~/.steam links, Flatpak."""
    home, seen, users = Path.home(), set(), []
    for root in (home / '.local/share/Steam', home / '.steam/steam', home / '.steam/root',
                 home / '.var/app/com.valvesoftware.Steam/.local/share/Steam'):
        try:
            real = root.resolve()
            if real in seen or not (root / 'userdata').is_dir():
                continue
            seen.add(real)
            users += [u for u in sorted((root / 'userdata').iterdir())
                      if u.name.isdigit() and u.name != '0' and (u / 'config').is_dir()]
        except OSError:
            continue
    return users


def steam_running():
    return subprocess.run(['pgrep', '-x', 'steam'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                          env=host_env()).returncode == 0 if shutil.which('pgrep') else False


def game_mode():
    """Running inside the Steam Deck's Game Mode (gamescope): Steam is the session there and cannot be restarted."""
    return 'gamescope' in os.environ.get('XDG_CURRENT_DESKTOP', '').lower() or bool(os.environ.get('GAMESCOPE_WAYLAND_DISPLAY'))


def _vdf_read(buf, pos):
    items = []
    while True:
        t = buf[pos]
        pos += 1
        if t == 8:
            return items, pos
        end = buf.index(b'\0', pos)
        key = buf[pos:end].decode('utf-8', 'replace')
        pos = end + 1
        if t == 0:
            val, pos = _vdf_read(buf, pos)
        elif t == 1:
            end = buf.index(b'\0', pos)
            val = buf[pos:end].decode('utf-8', 'replace')
            pos = end + 1
        elif t in (2, 3):
            val = struct.unpack_from('<i' if t == 2 else '<f', buf, pos)[0]
            pos += 4
        elif t == 7:
            val = struct.unpack_from('<Q', buf, pos)[0]
            pos += 8
        else:
            raise ValueError('unknown VDF field type %d' % t)
        items.append([t, key, val])


def _vdf_write(items):
    out = bytearray()
    for t, key, val in items:
        out.append(t)
        out += key.encode('utf-8') + b'\0'
        if t == 0:
            out += _vdf_write(val)
        elif t == 1:
            out += val.encode('utf-8') + b'\0'
        elif t == 2:
            out += struct.pack('<i', val)
        elif t == 3:
            out += struct.pack('<f', val)
        elif t == 7:
            out += struct.pack('<Q', val)
    out.append(8)
    return bytes(out)


def add_to_steam(program, dest, report=lambda text: None):
    """Halo 2 in each Steam account's library (non-Steam game) with artwork. Returns the number of accounts, and a
    note when Steam has to be restarted by the player."""
    users = steam_users()
    if not users:
        return 0, ''
    exe, name = '"%s"' % program, 'Halo 2'
    uid = (zlib.crc32((exe + name).encode('utf-8')) & 0xffffffff) | 0x80000000
    was_running, note = steam_running(), ''
    if was_running and not game_mode():
        report('Closing Steam to add Halo 2 to its library...')
        subprocess.run(['steam', '-shutdown'], env=host_env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(60):
            if not steam_running():
                break
            time.sleep(0.5)
    if steam_running():
        note = 'Restart Steam (or the Steam Deck) to see Halo 2 in the library.'
    for user in users:
        cfg = user / 'config'
        f = cfg / 'shortcuts.vdf'
        top = [[0, 'shortcuts', []]]
        if f.is_file() and f.stat().st_size:
            top = _vdf_read(f.read_bytes(), 0)[0]
            if not (f.with_name('shortcuts.vdf.halo2-backup')).exists():
                shutil.copyfile(f, f.with_name('shortcuts.vdf.halo2-backup'))
        shortcuts = next((it for it in top if it[0] == 0 and it[1].lower() == 'shortcuts'), None)
        if shortcuts is None:
            shortcuts = [0, 'shortcuts', []]
            top.append(shortcuts)

        def ours(entry):
            fields = {k.lower(): v for t, k, v in entry[2]} if entry[0] == 0 else {}
            e = str(fields.get('exe', ''))
            return e == exe or (fields.get('appname') == name and 'Halo2-Recomp' in e)
        grid = cfg / 'grid'
        grid.mkdir(parents=True, exist_ok=True)
        art = {'steam_portrait.png': '%dp.png', 'steam_wide.png': '%d.png', 'steam_hero.png': '%d_hero.png'}
        for src, pattern in art.items():
            if (ROOT / src).is_file():
                shutil.copyfile(ROOT / src, grid / (pattern % uid))
        icon = APPDIR / 'halo2-recomp.png'
        if icon.is_file():
            shutil.copyfile(icon, grid / ('%d_icon.png' % uid))
        entry = [[2, 'appid', uid - (1 << 32)], [1, 'AppName', name], [1, 'Exe', exe],
                 [1, 'StartDir', '"%s/"' % dest], [1, 'icon', str(grid / ('%d_icon.png' % uid))],
                 [1, 'ShortcutPath', ''], [1, 'LaunchOptions', ''], [2, 'IsHidden', 0],
                 [2, 'AllowDesktopConfig', 1], [2, 'AllowOverlay', 1], [2, 'OpenVR', 0], [2, 'Devkit', 0],
                 [1, 'DevkitGameID', ''], [2, 'DevkitOverrideAppID', 0], [2, 'LastPlayTime', 0],
                 [1, 'FlatpakAppID', ''], [0, 'tags', []]]
        kept = [e for e in shortcuts[2] if not ours(e)] + [[0, '', entry]]
        shortcuts[2] = [[0, str(i), e[2]] for i, e in enumerate(kept)]
        tmp = f.with_name('shortcuts.vdf.tmp')
        tmp.write_bytes(_vdf_write(top))
        tmp.replace(f)
    if was_running and not game_mode() and not steam_running() and shutil.which('steam'):
        report('Starting Steam again...')
        subprocess.Popen(['steam'], env=host_env(), start_new_session=True, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    return len(users), note


def make_desktop_icon(program):
    """A Halo 2 icon on the desktop (Steam Deck Desktop Mode): the menu entry's file, in the desktop folder."""
    out = subprocess.run(['xdg-user-dir', 'DESKTOP'], capture_output=True, text=True, env=host_env()).stdout.strip() \
        if shutil.which('xdg-user-dir') else ''
    desk = Path(out or Path.home() / 'Desktop')
    entry = Path(os.environ.get('XDG_DATA_HOME') or Path.home() / '.local/share') / 'applications/halo2-recomp.desktop'
    if desk.is_dir() and entry.is_file() and desk != Path.home():
        target = desk / 'Halo 2.desktop'
        shutil.copyfile(entry, target)
        target.chmod(0o755)         # KDE and GNOME start only executable (trusted) desktop files


def start_game(dest):
    dest = Path(dest)
    program = dest / IMAGE_NAME
    image = running_image()
    if runs_here(dest):
        program = image
    env = host_env()
    for key in ('APPIMAGE', 'APPDIR', 'ARGV0', 'OWD', 'H2_GAME_ISO', 'H2_MAPPACK_ISO'):
        env.pop(key, None)
    if program.is_file():
        argv = [str(program)]
    else:                                       # run from an unpacked AppDir (testing): the game itself
        argv = [str(BIN / ('h2server' if MODE == 'server' else 'halo2'))]
        env['H2_DIR'] = str(dest)
    subprocess.Popen(argv, env=env, cwd=str(dest), start_new_session=True,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def is_pi():
    try:
        return 'raspberry pi' in Path('/proc/device-tree/model').read_text(errors='ignore').lower()
    except OSError:
        return False


def admin_command():
    """How the service installer runs as root: as it is (root), passwordless sudo (Raspberry Pi OS's first user),
    else pkexec, which asks for the password in a window."""
    if os.geteuid() == 0:
        return []
    if shutil.which('sudo') and subprocess.run(['sudo', '-n', 'true'], env=host_env(), stdout=subprocess.DEVNULL,
                                               stderr=subprocess.DEVNULL).returncode == 0:
        return ['sudo', '-n']
    if shutil.which('pkexec'):
        return ['pkexec']
    raise ValueError('Installing the service needs administrator rights, and neither sudo nor pkexec can ask for '
                     'them here. In a terminal, run:\n  sudo ' + str(ROOT / 'install-service.sh'))


class ServiceInstaller(Installer):
    """The server package's Setup: service/install-service.sh as root does the work (the program in /opt/h2server,
    the game files in /srv/halo2, the service); its [SETUP] lines move the progress bar."""

    def install_service(self, game, pack, name, lcd, firewall, report):
        need = (0 if installed_game(SERVICE_DIR) else GAME_BYTES) + (PACK_BYTES if pack else 0) + 200_000_000
        if free_space(SERVICE_DIR) < need:
            raise ValueError('At least %.1f GB of free space is needed for %s.' % (need / 1e9, SERVICE_DIR))
        argv = admin_command() + [str(ROOT / 'install-service.sh')]
        argv += ['--iso', game] if game else []
        argv += ['--mappack-iso', pack] if pack else []
        argv += ['--name', name] if name else []
        argv += ['--lcd'] if lcd else []
        argv += [] if firewall else ['--no-firewall']
        said = []

        def on_line(line):
            m = re.match(r'\[SETUP\]\s*(\d+)% (.*)', line)
            if m:
                report(5 + int(m.group(1)) * 0.9, m.group(2))
            elif line.strip():
                said.append(line.strip())
                report(None, line.strip())
        report(2, 'Installing the service...')
        code, _ = self._run(argv, on_line)
        if code in (126, 127) and argv[0] == 'pkexec':
            raise ValueError('The administrator password was not given, so nothing was installed.')
        if code:
            raise ValueError('The server could not be installed:\n\n' + '\n'.join(said[-6:]))
        report(100, 'The server is installed and running.')
        return [line for line in said if 'reboot' in line.lower()]


def addresses():
    """This machine's network addresses, for the web page link."""
    out = subprocess.run(['hostname', '-I'], capture_output=True, text=True, env=host_env()).stdout.split() \
        if shutil.which('hostname') else []
    return [a for a in out if '.' in a and not a.startswith('127.')] or ['localhost']


# ---------------------------------------------------------------------------------------------------------------
# Headless
# ---------------------------------------------------------------------------------------------------------------
def headless(args):
    dest = Path(args.install).expanduser()
    dest = (Path(os.environ.get('OWD') or os.getcwd()) / dest).resolve() if not dest.is_absolute() else dest.resolve()
    if args.iso:
        os.environ['H2_GAME_ISO'] = str(Path(args.iso).expanduser().resolve())
    if args.mappack_iso:
        os.environ['H2_MAPPACK_ISO'] = str(Path(args.mappack_iso).expanduser().resolve())
    if args.vista_iso:
        os.environ['H2_VISTA_ISO'] = str(Path(args.vista_iso).expanduser().resolve())
    if getattr(args, 'vista_iso', None):
        os.environ['H2_VISTA_ISO'] = str(Path(args.vista_iso).expanduser().resolve())
    last = [-1]

    def report(pct, text):
        if int(pct) // 5 != last[0] // 5 or pct >= 100:
            last[0] = int(pct)
            print('[SETUP] %3d%% %s' % (pct, text.splitlines()[0]), flush=True)
    try:
        check_destination(dest)
        game, pack = find_discs(dest)
        if installed_game(dest):
            print('[SETUP] the game files are already installed in %s' % dest, flush=True)
            game = None
        elif not game:
            raise ValueError('No Halo 2 disc image found. Name it with --iso <image>, or put it beside the AppImage.')
        else:
            print('[SETUP] the Halo 2 disc: %s' % game, flush=True)
            check_game(game)
        if pack and installed_pack(dest):
            pack = None
        if pack:
            print('[SETUP] the Map Pack disc: %s' % pack, flush=True)
            check_pack(pack)
        # a Steam Deck (over SSH, say): the menu entry and desktop icon for Desktop Mode, and Steam's library
        # for Game Mode, but only while Steam is closed (Setup never closes it without asking)
        deck = MODE == 'game' and is_steam_deck()
        menu = not args.no_menu and (deck or bool(os.environ.get('DISPLAY') or os.environ.get('WAYLAND_DISPLAY')))
        to_steam = deck and not args.no_menu and not steam_running()
        if deck and not to_steam and not args.no_menu:
            print('[SETUP] Steam is running: start the AppImage with --setup in Desktop Mode to add Halo 2 to Steam',
                  flush=True)
        for w in Installer().install(dest, game, pack, menu, report, steam=to_steam, desktop=deck,
                                     textures=getattr(args, 'textures', False)):
            print('[SETUP] ' + w, flush=True)
        image = running_image()
        print('[SETUP] done. To %s, start %s' % ('run the server' if MODE == 'server' else 'play',
                                               image if runs_here(dest) else dest / IMAGE_NAME), flush=True)
        return 0
    except (OSError, ValueError, InterruptedError) as exc:
        print('[SETUP] ' + str(exc), file=sys.stderr, flush=True)
        return 1


# ---------------------------------------------------------------------------------------------------------------
# The window
# ---------------------------------------------------------------------------------------------------------------
LIGHT = dict(BG='#f3f7fb', BAR='#dde8f3', FIELD='#ffffff', LINE='#7ea8d2', FG='#10264a', MUTED='#6e809a',
             BUTTON='#246ca4', BUTTON_HOT='#3c8cce', TITLE_FILL='#0f3a75', TITLE_EDGE='#3d8ee0', TITLE_FG='#ffffff')
DARK = dict(BG='#08182f', BAR='#040d1e', FIELD='#0d2445', LINE='#3d8ee0', FG='#dce8f5', MUTED='#8aa3c0',
            BUTTON='#14406f', BUTTON_HOT='#1d5590', TITLE_FILL='#0f3a75', TITLE_EDGE='#3d8ee0', TITLE_FG='#ffffff')
ORANGE, ORANGE_HOT, ORANGE_EDGE, ON_ORANGE = '#e8891a', '#f5a03a', '#ffc070', '#101820'
SIDE_BG = '#030d20'                     # the art's own bottom colour, below it


def _ask(args):
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=1.5, env=host_env()).stdout
    except (OSError, subprocess.SubprocessError):
        return ''


def system_dark():
    """True when the desktop is in dark mode (the freedesktop portal, GNOME, KDE, GTK_THEME); light when nothing
    says so. H2_UI_THEME=light or dark overrides it."""
    force = os.environ.get('H2_UI_THEME', '').lower()
    if force in ('light', 'dark'):
        return force == 'dark'
    for method in ('ReadOne', 'Read'):
        out = _ask(['gdbus', 'call', '--session', '--dest', 'org.freedesktop.portal.Desktop',
                    '--object-path', '/org/freedesktop/portal/desktop',
                    '--method', 'org.freedesktop.portal.Settings.' + method,
                    'org.freedesktop.appearance', 'color-scheme'])
        m = re.search(r'uint32 (\d)', out)
        if m and m.group(1) in '12':
            return m.group(1) == '1'
    out = _ask(['gsettings', 'get', 'org.gnome.desktop.interface', 'color-scheme'])
    if 'prefer-dark' in out:
        return True
    if 'prefer-light' in out:
        return False
    if os.environ.get('GTK_THEME', '').lower().endswith(':dark'):
        return True
    kde = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'kdeglobals'
    try:
        cp = configparser.ConfigParser(interpolation=None, strict=False)
        cp.read(kde, encoding='utf-8')
        rgb = [int(v) for v in cp.get('Colors:Window', 'BackgroundNormal').split(',')[:3]]
        return sum(rgb) < 3 * 110
    except (configparser.Error, OSError, ValueError):
        pass
    return 'dark' in _ask(['gsettings', 'get', 'org.gnome.desktop.interface', 'gtk-theme']).lower()


VOICE_NAMES = ('English', 'Japanese', 'German', 'French', 'Spanish', 'Italian', 'Korean', 'Chinese')    # src/h2_voices.c
VOICE_FILES = [f[0][5:] for f in GAME_FILES if re.match(r'maps/(0\d[ab]_\w+|single_player_shared)\.map$', f[0])]


def voice_packs(dest):
    """The languages (h2_lang.h's index) whose voices are there: a complete pack in <dest>/Voices, or English in the
    game's own files."""
    return [i for i, n in enumerate(VOICE_NAMES)
            if all((Path(dest) / ('Voices/' + n if i else 'game_files/maps') / f).is_file() for f in VOICE_FILES)]


def pick(root, title, folder, start, filedialog):
    """A file or folder picker: the desktop's own (zenity, kdialog) when there is one, else Tk's."""
    start = str(start or Path.home())
    if shutil.which('zenity'):
        args = ['zenity', '--file-selection', '--title=' + title, '--filename=' + start.rstrip('/') + '/']
        args += ['--directory'] if folder else ['--file-filter=Disc images | *.iso *.ISO *.xiso *.XISO',
                                                '--file-filter=All files | *']
    elif shutil.which('kdialog'):
        args = ['kdialog', '--title', title] + (['--getexistingdirectory', start] if folder else
                                                 ['--getopenfilename', start, 'Disc images (*.iso *.ISO *.xiso *.XISO)'])
    else:
        args = None
    if args:
        try:
            r = subprocess.run(args, capture_output=True, text=True, env=host_env())
            if r.returncode in (0, 1):
                return r.stdout.strip()
        except OSError:
            pass
    if folder:
        return filedialog.askdirectory(parent=root, title=title, initialdir=start) or ''
    return filedialog.askopenfilename(parent=root, title=title, initialdir=start,
                                      filetypes=[('Disc images', '*.iso *.xiso *.ISO *.XISO'), ('All files', '*')]) or ''


def display_answers():
    """True when the X display in DISPLAY answers (Tk needs X; Wayland desktops have XWayland). Checked with a short
    timeout first: Xlib waits a long time for a display that is not there (a stale DISPLAY over SSH), and then
    Setup would hang instead of installing headless."""
    import socket
    m = re.match(r'^(?:unix)?([^:]*):(\d+)', os.environ.get('DISPLAY', ''))
    if not m:
        return False
    host, num = m.group(1), int(m.group(2))
    targets = []
    if host in ('', 'unix'):
        targets += [(socket.AF_UNIX, '\0/tmp/.X11-unix/X%d' % num), (socket.AF_UNIX, '/tmp/.X11-unix/X%d' % num)]
    if host not in ('', 'unix') or not targets:
        targets.append((socket.AF_INET, (host or 'localhost', 6000 + num)))
    for family, addr in targets:
        try:
            with socket.socket(family, socket.SOCK_STREAM) as so:
                so.settimeout(2)
                so.connect(addr)
                return True
        except OSError:
            continue
    return False


def gui(start_folder):
    import tkinter as tk
    from tkinter import ttk, filedialog, messagebox
    try:
        if not display_answers():
            raise tk.TclError('no X display answers at "%s"' % os.environ.get('DISPLAY', ''))
        root = tk.Tk(className='halo2-recomp-setup')
    except tk.TclError as exc:
        print('Setup cannot open a window (%s). Install from a terminal instead:\n  %s --install <folder> '
              '[--iso <Halo 2 disc image>]' % (exc, os.environ.get('APPIMAGE', 'Halo2-Recomp.AppImage')),
              file=sys.stderr)
        return 2
    c = DARK if system_dark() else LIGHT
    root.title(TITLE + (' ' + VERSION if VERSION else ''))
    root.geometry('900x600')
    root.minsize(900, 600)
    root.configure(bg=c['BG'])
    font = ('DejaVu Sans', 10)
    style = ttk.Style()
    style.theme_use('clam')
    style.configure('.', background=c['BG'], foreground=c['FG'], fieldbackground=c['FIELD'],
                    bordercolor=c['LINE'], lightcolor=c['LINE'], darkcolor=c['LINE'], troughcolor=c['FIELD'],
                    focuscolor=ORANGE, font=font)
    style.configure('TButton', padding=(16, 8), background=c['BUTTON'], foreground='#ffffff',
                    font=('DejaVu Sans', 10, 'bold'))
    style.map('TButton', background=[('disabled', c['BAR']), ('active', c['BUTTON_HOT'])],
              foreground=[('disabled', c['MUTED'])])
    style.configure('Next.TButton', background=ORANGE, foreground=ON_ORANGE, bordercolor=ORANGE_EDGE)
    style.map('Next.TButton', background=[('disabled', c['BAR']), ('active', ORANGE_HOT)],
              foreground=[('disabled', c['MUTED'])])
    style.configure('TCheckbutton', padding=6, background=c['BG'], indicatorbackground=c['FIELD'],
                    indicatorforeground=c['FG'])
    style.map('TCheckbutton', background=[('active', c['BG'])], indicatorbackground=[('selected', ORANGE)])
    style.configure('TEntry', insertcolor=c['FG'], padding=6, foreground=c['FG'])
    style.configure('TProgressbar', background=ORANGE, thickness=18)

    icon_file = APPDIR / 'halo2-recomp.png'
    if icon_file.is_file():
        icon = tk.PhotoImage(file=str(icon_file))
        root.iconphoto(True, icon.subsample(max(1, icon.width() // 128)))
    sidebar = tk.Frame(root, bg=SIDE_BG, width=290)
    sidebar.pack(side='left', fill='y')
    sidebar.pack_propagate(False)
    side_file = ROOT / 'side.png'
    if side_file.is_file():
        side = tk.PhotoImage(file=str(side_file))
        tk.Label(sidebar, image=side, bg=SIDE_BG, borderwidth=0).pack(anchor='n')
    shell = tk.Frame(root, bg=c['BG'])
    shell.pack(fill='both', expand=True)
    header = tk.Canvas(shell, height=84, bg=c['BG'], highlightthickness=0)
    header.pack(fill='x', side='top')
    title = ['']

    def draw_header(event=None):
        # the title frame of the art: a band with two cut corners, a thin outline around it
        header.delete('all')
        w = max(420, header.winfo_width())
        x0, y0, x1, y1, k = 20, 20, w - 20, 70, 14
        outer = [x0 - 5, y0 - 5, x1 + 5, y0 - 5, x1 + 5, y1 + 5 - k, x1 + 5 - k, y1 + 5, x0 - 5, y1 + 5, x0 - 5, y0 - 5 + k]
        header.create_polygon(outer, fill='', outline=c['TITLE_EDGE'], width=1)
        inner = [x0 + k, y0, x1, y0, x1, y1 - k, x1 - k, y1, x0, y1, x0, y0 + k]
        header.create_polygon(inner, fill=c['TITLE_FILL'], outline=c['TITLE_EDGE'], width=2)
        header.create_text(x0 + 22, (y0 + y1) // 2, text=title[0], anchor='w', fill=c['TITLE_FG'],
                           font=('DejaVu Sans', 17, 'bold'))
    header.bind('<Configure>', draw_header)
    bar = tk.Frame(shell, bg=c['BAR'], padx=18, pady=12)
    bar.pack(fill='x', side='bottom')
    body = tk.Frame(shell, bg=c['BG'], padx=26, pady=10)
    body.pack(fill='both', expand=True)

    WELCOME, FOLDER, GAME, PACK, VERIFY, OPTIONS, READY, INSTALL, DONE = range(9)
    s = dict(step=WELCOME, busy=False, history=[], reuse_game=False, pack_done=False, warnings=[],
             found_game=None, found_pack=None)
    destination = tk.StringVar(value=str(start_folder))
    game = tk.StringVar()
    pack = tk.StringVar()
    menu = tk.BooleanVar(value=True)
    server_name = tk.StringVar(value='Halo 2 Server')
    lcd = tk.BooleanVar(value=False)
    firewall = tk.BooleanVar(value=True)
    service = MODE == 'service'
    deck = MODE == 'game' and is_steam_deck()
    has_steam = MODE == 'game' and bool(steam_users())
    steam = tk.BooleanVar(value=deck or has_steam)
    desktop_icon = tk.BooleanVar(value=deck)
    launch = tk.BooleanVar(value=True)
    hires = tk.BooleanVar(value=False)      # unticked by default, as the Windows Setup (a 3.8 GB download)
    progress = tk.DoubleVar()
    status = tk.StringVar()
    events = queue.Queue()
    installer = ServiceInstaller() if service else Installer()

    def label(text, size=10, bold=False, muted=False, pad=12):
        if size >= 17:                                   # the page's heading goes in the title frame
            title[0] = text.upper()
            draw_header()
            return None
        w = tk.Label(body, text=text, bg=c['BG'], fg=c['MUTED'] if muted else c['FG'], justify='left', anchor='w',
                     wraplength=540, font=('DejaVu Sans', size, 'bold' if bold else 'normal'))
        w.pack(fill='x', pady=(0, pad))
        return w

    def source_row(var, title_text, folder_title):
        ttk.Entry(body, textvariable=var).pack(fill='x', pady=(0, 8))
        row = tk.Frame(body, bg=c['BG'])
        row.pack(fill='x', pady=(0, 14))

        def browse(folder):
            start = Path(var.get()).parent if var.get() else (disc_folders(destination.get()) or [Path.home()])[0]
            chosen = pick(root, folder_title if folder else title_text, folder, start, filedialog)
            if chosen:
                var.set(chosen)
        ttk.Button(row, text='Disc image...', command=lambda: browse(False)).pack(side='left', padx=(0, 8))
        ttk.Button(row, text='Folder...', command=lambda: browse(True)).pack(side='left')

    def size_text(n):
        return '%.1f GB' % (n / 1e9)

    def render():
        for child in body.winfo_children():
            child.destroy()
        step = s['step']
        back.configure(state='normal' if s['history'] and step not in (VERIFY, INSTALL, DONE) else 'disabled')
        next_button.configure(text='Next  →', state='normal')
        close_button.configure(text='Stop' if step == INSTALL else 'Close')
        if step == WELCOME and MODE != 'game':
            label('Welcome to the Halo 2 Server', 20)
            label('A System Link dedicated server for Halo 2 Recomp: players on your network (or VPN) see it in '
                  'System Link, and you run it from its web page.', 13, pad=16)
            label('Setup copies the game files from your Halo 2 disc (' + DISC_NAMES + '), brings them to title update 1.5 '
                  'and checks every file. The Halo 2 Multiplayer Map Pack disc is optional.')
            if service:
                label('The server is installed as a service: it starts with this ' + ('Raspberry Pi' if is_pi() else
                      'computer') + ', with no window, and keeps its files in ' + str(SERVICE_DIR) + '. Setup asks '
                      'for your password when it needs administrator rights.')
            else:
                label('Everything (game files, settings, logs) stays in the folder you choose. No administrator '
                      'access is needed. The server runs with an icon in the system tray.')
            if s['found_game']:
                label('Found: ' + Path(s['found_game']).name + (' and ' + Path(s['found_pack']).name
                                                                if s['found_pack'] else ''), muted=True)
        elif step == WELCOME:
            label('Welcome to Halo 2 Recomp', 20)
            label('The original Xbox Halo 2 with title update 1.5, running natively on Linux.', 13, pad=16)
            label('Setup copies the game files from your Halo 2 disc, brings them to title update 1.5 and checks '
                  'every file. You need the Halo 2 disc (' + DISC_NAMES + ') as a disc image (.iso, .xiso) or a folder '
                  'with its files. The Halo 2 Multiplayer Map Pack disc is optional.')
            label('Everything (game files, saves, settings, logs) stays in the folder you choose. No administrator '
                  'access is needed.')
            if s['found_game']:
                label('Found: ' + Path(s['found_game']).name + (' and ' + Path(s['found_pack']).name
                                                                if s['found_pack'] else ''), muted=True)
        elif step == FOLDER:
            label('Choose the install folder', 20)
            label('Install into an empty folder, the folder this AppImage is in, or an existing ' +
                  ('Halo 2 Server' if MODE == 'server' else 'Halo 2 Recomp') + ' folder (Setup keeps the game files '
                  'already there). ' + ('The .home folder beside this AppImage is its portable folder: the game goes '
                  'into it, and you keep starting this AppImage.' if portable_folder() else
                  'Setup puts a copy of the AppImage in it: start that one' +
                  (' to run the server.' if MODE == 'server' else ' to play.')))
            ttk.Entry(body, textvariable=destination).pack(fill='x', pady=(4, 8))
            row = tk.Frame(body, bg=c['BG'])
            row.pack(fill='x')

            def browse():
                chosen = pick(root, 'Choose the folder for Halo 2', True, Path(destination.get()).parent, filedialog)
                if chosen:
                    folder = Path(chosen)
                    if not usable_as_is(folder):
                        folder /= 'Halo 2 Recomp'
                    destination.set(str(folder))
            ttk.Button(row, text='Browse...', command=browse).pack(side='right')
            image = running_image()
            if image:
                ttk.Button(row, text='Use this AppImage’s folder',
                           command=lambda: destination.set(str(image.parent))).pack(side='right', padx=8)
            try:
                label('Free space there: ' + size_text(free_space(destination.get())) + '   (the game needs ' +
                      size_text(GAME_BYTES) + ')', muted=True, pad=0).pack_configure(pady=(16, 0))
            except OSError:
                pass
        elif step == GAME:
            label('Your copy of the game', 20)
            label('Select your Halo 2 disc (' + DISC_NAMES + '): a disc image (.iso, .xiso) or a folder with its files. '
                  'Setup checks it before installing; the disc image itself is only read.')
            source_row(game, 'Choose your Halo 2 disc image', 'Choose the folder with the Halo 2 disc\'s files')
            if s['found_game'] and game.get() == s['found_game']:
                label('Found beside Setup.', muted=True)
        elif step == PACK:
            label('Multiplayer Map Pack (optional)', 20)
            label('If you have the Halo 2 Multiplayer Map Pack disc, Setup adds its nine maps. Leave this empty to '
                  'skip it; you can run Setup again later to add them.')
            source_row(pack, 'Choose the Map Pack disc image', 'Choose the folder with the Map Pack disc\'s files')
            if s['found_pack'] and pack.get() == s['found_pack']:
                label('Found beside Setup.', muted=True)
        elif step == VERIFY:
            label('Checking your discs', 20)
            label('Reading the disc file lists and the game program...')
            pb = ttk.Progressbar(body, mode='indeterminate')
            pb.pack(fill='x', pady=16)
            pb.start(12)
            tk.Label(body, textvariable=status, bg=c['BG'], fg=c['FG'], wraplength=540, anchor='w',
                     justify='left').pack(fill='x')
            next_button.configure(state='disabled')
        elif step == OPTIONS:
            label('Options', 20)
            if MODE != 'game':
                label('The server\'s name in System Link (up to 19 letters; the web page can change it later):',
                      pad=4)
                ttk.Entry(body, textvariable=server_name).pack(fill='x', pady=(0, 14))
            if service:
                ttk.Checkbutton(body, text='Open the firewall for System Link and the web page (ufw, firewalld)',
                                variable=firewall).pack(anchor='w')
                if is_pi():
                    ttk.Checkbutton(body, text='Show the server\'s status on a Waveshare 1.3inch LCD HAT',
                                    variable=lcd).pack(anchor='w')
                    label('The HAT needs SPI, which Setup turns on: restart the Pi once afterwards.', muted=True)
            elif MODE == 'server':      # the server AppImage keeps its menu entries itself (AppRun, each start)
                label('Halo 2 Server and Halo 2 Server (Terminal) are added to the application menu.', muted=True)
            else:
                if deck:
                    label('This is a Steam Deck: Setup can put Halo 2 in both modes.', pad=6)
                ttk.Checkbutton(body, text='Add Halo 2 to the application menu', variable=menu).pack(anchor='w')
                ttk.Checkbutton(body, text='Put a Halo 2 icon on the desktop' + (' (Desktop Mode)' if deck else ''),
                                variable=desktop_icon).pack(anchor='w')
                if has_steam:
                    ttk.Checkbutton(body, text='Add Halo 2 to Steam' + (' (Game Mode: Library > Non-Steam)' if deck
                                                                         else ' (Library > Non-Steam)'),
                                    variable=steam).pack(anchor='w')
                    label('With its cover art. Steam closes for a moment and starts again to show it.', muted=True)
                else:
                    label('For Steam: after Setup, open Steam and choose Add a Game > Add a Non-Steam Game > Halo 2.',
                          muted=True)
                if TEXTURES:
                    if textures_installed(destination.get()):
                        label('The hi-res texture pack (revision %s) is installed.' % TEXTURES['version'],
                              muted=True).pack_configure(pady=(10, 0))
                    else:
                        older = textures_older(destination.get())
                        ttk.Checkbutton(body, variable=hires, text=(
                            'Update the hi-res texture pack to revision %s' % TEXTURES['version'] if older else
                            'Install the hi-res texture pack (4x textures)')
                            ).pack(anchor='w', pady=(10, 0))
                        if textures_patchable(destination.get()):
                            label('Only the update is downloaded (about %.1f MB): the textures that changed since '
                                  'revision %s.' % (max(0.1, TEXTURES['patch']['bytes'] / 1e6),
                                                    TEXTURES['patch']['version']), muted=True)
                        else:
                            label('About %.1f GB to download from GitHub and %.1f GB on disk. Texture parts beside '
                                  'the AppImage are used instead of downloading. F1 > Hi-res textures turns it on and '
                                  'off.' % (TEXTURES['download'] / 1e9, TEXTURES['unpacked'] / 1e9), muted=True)
        elif step == READY:
            label('Ready to install', 20)
            label('Folder:\n' + destination.get())
            label('Halo 2 disc:\n' + ('Keep the game files already installed' if s['reuse_game'] else game.get()))
            label('Map Pack:\n' + ('Already installed' if s['pack_done'] else pack.get() or 'Skip'))
            if MODE != 'game':
                label('Server name: ' + server_name.get().strip())
            if service:
                label('Runs as a service (starts with the system), in ' + str(SERVICE_DIR) + '. Firewall: ' +
                      ('opened' if firewall.get() else 'left alone') + ('. LCD HAT: yes' if lcd.get() else ''))
            elif MODE == 'game':
                label('Application menu: ' + ('Yes' if menu.get() else 'No') + '     Desktop icon: ' +
                      ('Yes' if desktop_icon.get() else 'No') +
                      ('     Steam: ' + ('Yes' if steam.get() else 'No') if has_steam else ''))
                if TEXTURES and hires.get() and not textures_installed(destination.get()):
                    label('Hi-res texture pack: download %s, then unpack' % (
                        'the %.1f MB update' % max(0.1, TEXTURES['patch']['bytes'] / 1e6)
                        if textures_patchable(destination.get()) else '%.1f GB' % (TEXTURES['download'] / 1e9)))
            next_button.configure(text='Install')
        elif step == INSTALL:
            label('Installing', 20)
            label('Game files  →  title update 1.5  →  Map Pack  →  ' + ('hi-res textures  →  ' if hires.get() else '')
                  + ('the service' if service else 'program and menu entry'), muted=True)
            ttk.Progressbar(body, variable=progress, maximum=100).pack(fill='x', pady=16)
            tk.Label(body, textvariable=status, bg=c['BG'], fg=c['FG'], wraplength=540, anchor='w',
                     justify='left').pack(fill='x')
            label('This takes a few minutes.', muted=True).pack_configure(pady=(12, 0))
            next_button.configure(state='disabled')
        elif MODE != 'game':
            label('The server is ready', 20)
            web = ['http://%s:8080/' % a for a in addresses()]
            if service:
                label('The Halo 2 Server is installed as a service in ' + str(SERVICE_DIR) + '. It is running now and '
                      'starts with the system. Players see it in System Link.')
            else:
                label('The Halo 2 Server is installed in:\n' + destination.get() + '\nTo run it, start ' +
                      IMAGE_NAME + ' in that folder' + (', or Halo 2 Server in the application menu.' if menu.get()
                                                        else '.'))
            label('Its web page (settings, players, playlist): ' + '   '.join(web) +
                  '\nThe first visit asks you to make a password.')
            for w in s['warnings']:
                label(w, muted=True)
            if not service:
                ttk.Checkbutton(body, text='Start the server now', variable=launch).pack(anchor='w', pady=(0, 10))
            ttk.Button(body, text='Open the web page',
                       command=lambda: subprocess.Popen(['xdg-open', 'http://localhost:8080/'], env=host_env(),
                                                        stdout=subprocess.DEVNULL,
                                                        stderr=subprocess.DEVNULL)).pack(anchor='w')
            next_button.configure(text='Finish')
        else:
            label('Halo 2 is ready', 20)
            label('Halo 2 Recomp is installed in:\n' + destination.get())
            label('To play, start ' + (running_image().name if runs_here(Path(destination.get())) else IMAGE_NAME + ' in that folder') +
                  (', or Halo 2 in the application menu.' if menu.get() else '.'))
            if has_steam and steam.get():
                label('In Steam' + (' and the Steam Deck\'s Game Mode' if deck else '') +
                      ': Library > Non-Steam > Halo 2.')
            for w in s['warnings']:
                label(w, muted=True)
            label('In the game, the settings open with View + Menu pressed together (Back + Start on a controller)'
                  + (', or a tap on the screen and then the gear in the top right corner.' if deck else
                     ', or F1 on the keyboard.'), muted=True)
            ttk.Checkbutton(body, text='Start Halo 2 now', variable=launch).pack(anchor='w', pady=(0, 10))
            ttk.Button(body, text='Open the install folder',
                       command=lambda: subprocess.Popen(['xdg-open', destination.get()], env=host_env(),
                                                        stdout=subprocess.DEVNULL,
                                                        stderr=subprocess.DEVNULL)).pack(anchor='w')
            next_button.configure(text='Finish')

    def go(step):
        if s['step'] not in (VERIFY,):
            s['history'].append(s['step'])
        s['step'] = step
        render()

    def after_folder():
        if not s['reuse_game']:
            return GAME
        return OPTIONS if s['pack_done'] else PACK

    def verify_worker(g, p):
        try:
            if g:
                kind = check_game(g, lambda t: events.put(('status', t)))
                events.put(('status', 'The Halo 2 disc is the supported release (' + kind + ').'))
            if p:
                check_pack(p, lambda t: events.put(('status', t)))
            events.put(('verified',))
        except (OSError, ValueError) as exc:
            events.put(('verify-error', str(exc), GAME if g and 'Map Pack' not in str(exc) else PACK))

    def install_worker(dest, g, p, m):
        try:
            report = lambda pct, text: events.put(('progress', pct, text))
            if service:
                warnings = installer.install_service(g, p, server_name.get().strip()[:19], lcd.get(), firewall.get(),
                                                     report)
            else:
                warnings = installer.install(dest, g, p, m, report, server_name.get().strip()[:19],
                                             steam=has_steam and steam.get(), desktop=desktop_icon.get(),
                                             textures=hires.get())
            events.put(('done', warnings))
        except (OSError, ValueError, InterruptedError) as exc:
            events.put(('error', str(exc)))

    def advance():
        step = s['step']
        if step == DONE:
            if launch.get() and not service:
                try:
                    start_game(destination.get())
                except OSError as exc:
                    messagebox.showerror('Halo 2 could not be started', str(exc), parent=root)
                    return
            root.destroy()
            return
        if step == WELCOME and service:      # the folder is the service's: /srv/halo2
            s['reuse_game'] = installed_game(SERVICE_DIR)
            s['pack_done'] = installed_pack(SERVICE_DIR)
            if not game.get() and s['found_game']:
                game.set(s['found_game'])
            if not pack.get() and s['found_pack']:
                pack.set(s['found_pack'])
            go(after_folder())
        elif step == WELCOME:
            go(FOLDER)
        elif step == FOLDER:
            p = Path(destination.get().strip()).expanduser()
            try:
                check_destination(p)
                p = p.resolve()
            except (OSError, ValueError) as exc:
                messagebox.showerror('Install folder', str(exc), parent=root)
                return
            destination.set(str(p))
            s['reuse_game'] = installed_game(p)
            s['pack_done'] = installed_pack(p)
            if not s['found_game'] or not s['found_pack']:      # the install folder is a place to look too
                g, k = find_discs(p)
                s['found_game'] = s['found_game'] or g
                s['found_pack'] = s['found_pack'] or k
            if not game.get() and s['found_game']:
                game.set(s['found_game'])
            if not pack.get() and s['found_pack']:
                pack.set(s['found_pack'])
            go(after_folder())
        elif step == GAME:
            if not game.get().strip():
                messagebox.showerror('Halo 2 disc', 'Select your Halo 2 disc image or the folder with its files.',
                                     parent=root)
                return
            if s['pack_done']:
                start_verify()
            else:
                go(PACK)
        elif step == PACK:
            start_verify()
        elif step == OPTIONS:
            go(READY)
        elif step == READY:
            go(INSTALL)
            s['busy'] = True
            threading.Thread(target=install_worker, daemon=True, args=(
                destination.get(), None if s['reuse_game'] else game.get().strip(),
                None if s['pack_done'] else (pack.get().strip() or None), menu.get())).start()

    def start_verify():
        g = None if s['reuse_game'] else game.get().strip()
        p = None if s['pack_done'] else (pack.get().strip() or None)
        if not g and not p:
            go(OPTIONS)
            return
        s['history'].append(s['step'])
        s['step'] = VERIFY
        s['busy'] = True
        status.set('')
        render()
        threading.Thread(target=verify_worker, args=(g, p), daemon=True).start()

    def previous():
        if s['history']:
            s['step'] = s['history'].pop()
            render()

    def poll():
        try:
            while True:
                ev = events.get_nowait()
                if ev[0] == 'status':
                    status.set(ev[1])
                elif ev[0] == 'progress':
                    if ev[1] is None:
                        status.set(ev[2])
                    else:
                        progress.set(ev[1])
                        status.set('%d%%  %s' % (ev[1], ev[2]))
                elif ev[0] == 'verified':
                    s['busy'] = False
                    s['step'] = OPTIONS
                    render()
                elif ev[0] == 'verify-error':
                    s['busy'] = False
                    s['step'] = ev[2]
                    while s['history'] and s['history'][-1] >= ev[2]:
                        s['history'].pop()
                    render()
                    messagebox.showerror('The disc could not be used', ev[1], parent=root)
                elif ev[0] == 'found':
                    s['found_game'], s['found_pack'] = ev[1], ev[2]
                    if s['step'] == WELCOME:
                        render()
                elif ev[0] == 'done':
                    s['busy'] = False
                    s['warnings'] = ev[1]
                    s['history'] = []
                    s['step'] = DONE
                    render()
                elif ev[0] == 'error':
                    s['busy'] = False
                    s['step'] = READY
                    s['history'].pop() if s['history'] and s['history'][-1] == READY else None
                    render()
                    messagebox.showerror('Setup stopped', ev[1], parent=root)
        except queue.Empty:
            pass
        root.after(100, poll)

    def close():
        if s['busy']:
            if service:
                messagebox.showinfo('Setup is busy', 'Please let the installation finish.', parent=root)
            elif s['step'] == INSTALL and messagebox.askyesno(
                    'Stop Setup?', 'Stop setting up the game files? You can run Setup again later.', parent=root):
                installer.stop()
            return
        root.destroy()

    def scan():
        g, p = find_discs(start_folder)
        events.put(('found', g, p))

    close_button = ttk.Button(bar, text='Close', command=close)
    close_button.pack(side='left')
    next_button = ttk.Button(bar, text='Next', command=advance, style='Next.TButton')
    next_button.pack(side='right')
    back = ttk.Button(bar, text='←  Back', command=previous)
    back.pack(side='right', padx=8)
    root.protocol('WM_DELETE_WINDOW', close)
    root.bind('<Return>', lambda e: next_button.instate(['!disabled']) and advance())
    render()
    threading.Thread(target=scan, daemon=True).start()
    poll()
    root.mainloop()
    return 0


def default_folder():
    """The AppImage's portable folder (<AppImage>.home), its own folder when the game is installed there, else
    ~/Games/Halo 2 Recomp."""
    if MODE == 'service':
        return SERVICE_DIR
    if os.environ.get('H2_DIR'):
        return Path(os.environ['H2_DIR'])
    if portable_folder():
        return portable_folder()
    image = running_image()
    if image and installed_game(image.parent):
        return image.parent
    return DEFAULT_FOLDER


def textures_job(args):
    """--textures-job <folder>: the game's F1 menu (linux-game/texture_job_linux.c) installs or updates the hi-res
    texture pack while the game runs. No window; for the game to read: "PROGRESS <permille> 1000 <PHASE> <text>",
    then "DONE" or "ERROR <why>". Exit 0 done, 2 stopped (--cancel <file> appeared, or the game (--parent) ended;
    the download so far is kept for the next run), 1 failed."""
    dest = Path(args.textures_job).expanduser().resolve()
    inst = Installer()
    state = {'last': None}

    def say(line):
        try:
            print(line, flush=True)
        except (BrokenPipeError, OSError):     # the game is gone: stop
            inst.stop()

    def report(pct, text):
        text = (text or '').splitlines()[0] if text else ''
        phase = ('VERIFYING' if text.startswith('Checking') else 'EXTRACTING' if text.startswith('Unpacking')
                 else 'DOWNLOADING' if text.startswith('Downloading') else 'STARTING')
        pm = max(0, min(1000, int((pct or 0) * 10)))
        line = 'PROGRESS %d 1000 %s %s' % (pm, phase, text)
        if line != state['last']:
            state['last'] = line
            say(line)

    def watch():
        while not inst.stopped:
            if args.cancel and os.path.exists(args.cancel):
                inst.stop()
                break
            if args.parent:
                try:
                    os.kill(args.parent, 0)
                except ProcessLookupError:
                    inst.stop()
                    break
                except OSError:
                    pass
            time.sleep(0.5)

    threading.Thread(target=watch, daemon=True).start()
    try:
        if not TEXTURES:
            raise ValueError('This build carries no texture pack list.')
        if not (dest / 'game_files').is_dir():
            raise ValueError('No installed game in ' + str(dest) + '.')
        if textures_installed(dest):
            say('DONE')
            return 0
        need = (TEXTURES['patch']['bytes'] * 3 + 200_000_000 if textures_patchable(dest) else
                TEXTURES['unpacked'] + max(p['bytes'] for p in TEXTURES['parts']) + 200_000_000)
        if free_space(dest) < need:
            raise ValueError('It needs %.1f GB of free space in %s.' % (need / 1e9, dest))
        (dest / 'data' / 'logs').mkdir(parents=True, exist_ok=True)
        inst.log_file = (dest / 'data' / 'logs' / time.strftime('textures-%Y%m%d-%H%M%S.log')).open(
            'w', encoding='utf-8')
        inst.log('Halo 2 Recomp %s: the hi-res texture pack (revision %s) into %s' % (VERSION, TEXTURES['version'],
                                                                                     dest))
        report(0, 'Starting')
        inst.install_textures(dest, report, 0, 100)
        inst.log('installed')
        say('DONE')
        return 0
    except InterruptedError:
        inst.log('stopped')
        shutil.rmtree(dest / 'textures.new', ignore_errors=True)     # half unpacked: the downloads stay
        return 2
    except Exception as e:      # noqa: BLE001 (any failure is shown in the menu)
        if inst.stopped:
            shutil.rmtree(dest / 'textures.new', ignore_errors=True)
            return 2
        why = str(e).splitlines()[0] if str(e) else type(e).__name__
        if isinstance(e, (urllib.error.URLError, ConnectionError, TimeoutError)):
            why = 'No connection to the download server (%s).' % why
        inst.log('failed: ' + why)
        say('ERROR ' + why)
        return 1
    finally:
        if args.cancel:
            try:
                os.unlink(args.cancel)
            except OSError:
                pass


def textures_status(args):
    """--textures-status <folder>: one line, "current", "older", "other" (a folder that is not an official pack)
    or "none"."""
    dest = Path(args.textures_status).expanduser().resolve()
    if not (dest / 'textures').is_dir():
        print('none')
    elif textures_installed(dest):
        print('current')
    elif textures_older(dest):
        print('older')
    else:
        print('other')
    return 0


# ---- the game's own update (the Linux F1 menu, linux-game/update_linux.c), as the Windows game's update check and
# Halo2 Updater.exe: the newest GitHub release's AppImage replaces the one the game runs from ----
UPDATE_REPO = 'dalves408/halo2-recomp'
UPDATE_EVERY = 2 * 60 * 60          # seconds between two looks at GitHub (data/update.ini keeps the last answer)


def _version_parts(text):
    """"v1.2.3" or "1.2" -> (1, 2, 3) / (1, 2, 0)."""
    nums = [int(n) for n in re.findall(r'\d+', text or '')[:3]]
    return tuple(nums + [0] * (3 - len(nums)))


def _update_ini(dest):
    return dest / 'data' / 'update.ini'


def _update_off(dest):
    """Why this copy is not updated by the game (None: it is): RecompLauncher looks after it (started by it, or a
    folder it installed, as the Windows game's upd_launcher_managed), or it is not run from an AppImage."""
    if os.environ.get('RECOMPLAUNCHER') == '1' or (dest / 'recompdata').is_dir():
        return 'RecompLauncher updates this copy'
    if not running_image():
        return 'not started from its AppImage'
    return None


def _github_json(url):
    request = urllib.request.Request(url, headers={'User-Agent': 'Halo2-Recomp-Linux-UpdateCheck',
                                                   'Accept': 'application/vnd.github+json'})
    with urllib.request.urlopen(request, timeout=10, context=_ssl_context()) as response:
        return json.loads(response.read(1 << 20).decode('utf-8'))


def _latest_release():
    """{'version', 'name', 'url', 'bytes', 'sha256'} of the newest release's game AppImage for this machine, or None
    when it has none."""
    repo = os.environ.get('RECOMP_UPDATE_REPO') or UPDATE_REPO
    release = _github_json('https://api.github.com/repos/%s/releases/latest' % repo)
    tag = release.get('tag_name') or ''
    pattern = re.compile(r'Halo2-Recomp-[0-9.]+-%s\.AppImage' % re.escape(os.uname().machine))
    assets = release.get('assets') or []
    for asset in assets:
        name = asset.get('name') or ''
        if not pattern.fullmatch(name):
            continue
        url = asset.get('browser_download_url') or ''
        if not url.startswith('https://github.com/%s/releases/download/' % repo):
            continue
        digest = asset.get('digest') or ''
        sha = digest[7:] if digest.startswith('sha256:') else ''
        if not sha:     # an older release with no digest: its .sha256 file
            for other in assets:
                if other.get('name') == name + '.sha256':
                    request = urllib.request.Request(other.get('browser_download_url') or '',
                                                     headers={'User-Agent': 'Halo2-Recomp-Linux-UpdateCheck'})
                    with urllib.request.urlopen(request, timeout=10, context=_ssl_context()) as response:
                        sha = response.read(4096).decode('ascii', 'replace').split()[0]
        if not re.fullmatch(r'[0-9a-fA-F]{64}', sha or ''):
            return None
        return {'version': tag.lstrip('vV'), 'name': name, 'url': url, 'bytes': int(asset.get('size') or 0),
                'sha256': sha.lower()}
    return None


def update_check(args):
    """--update-check <folder>: one line for the game's F1 menu: "AVAILABLE <version> <bytes>", "CURRENT <version>",
    "OFF <why>" or "FAILED <why>". GitHub is asked at most once every 2 hours (the answer is kept in
    data/update.ini). RECOMP_UPDATE_REPO=owner/name asks another repository (tests)."""
    dest = Path(args.update_check).expanduser().resolve()
    why = _update_off(dest)
    if why:
        print('OFF ' + why, flush=True)
        return 0
    ini = configparser.ConfigParser(interpolation=None)
    try:
        ini.read(_update_ini(dest), encoding='utf-8')
    except (OSError, configparser.Error):
        pass
    sec = ini['update'] if ini.has_section('update') else {}
    try:
        then = int(sec.get('last_check', '0'))
    except ValueError:
        then = 0
    now = int(time.time())
    if not (then > 0 and 0 <= now - then < UPDATE_EVERY and sec.get('repo', '') == (
            os.environ.get('RECOMP_UPDATE_REPO') or UPDATE_REPO)):
        try:
            latest = _latest_release()
        except Exception as e:      # noqa: BLE001 (offline, GitHub's limit: asked again at the next start)
            print('FAILED %s' % (str(e).splitlines()[0] if str(e) else type(e).__name__), flush=True)
            return 0
        ini['update'] = {'last_check': str(now), 'repo': os.environ.get('RECOMP_UPDATE_REPO') or UPDATE_REPO}
        if latest:
            ini['update'].update({k: str(v) for k, v in latest.items()})
        try:
            _update_ini(dest).parent.mkdir(parents=True, exist_ok=True)
            with _update_ini(dest).open('w', encoding='utf-8') as f:
                ini.write(f)
        except OSError:
            pass
        sec = ini['update']
    if sec.get('url') and _version_parts(sec.get('version')) > _version_parts(VERSION):
        print('AVAILABLE %s %s' % (sec.get('version'), sec.get('bytes', '0')), flush=True)
    else:
        print('CURRENT %s' % VERSION, flush=True)
    return 0


def _watch(inst, args):
    """Stops inst when the --cancel file appears or the game (--parent) has ended."""
    def run():
        while not inst.stopped:
            if args.cancel and os.path.exists(args.cancel):
                inst.stop()
                break
            if args.parent:
                try:
                    os.kill(args.parent, 0)
                except ProcessLookupError:
                    inst.stop()
                    break
                except OSError:
                    pass
            time.sleep(0.5)
    threading.Thread(target=run, daemon=True).start()


def update_job(args):
    """--update-job <folder>: downloads the release update_check found (data/update.ini), checks its SHA-256 and
    that it is an AppImage, and puts it in place of the AppImage the game runs from ($APPIMAGE; the running game
    keeps the old one open, so the new one starts with the next start). The game files, data/ (saves, settings,
    keys) and textures/ are not touched. Prints "PROGRESS <permille> 1000 <PHASE> <text>", then "DONE <version>" or
    "ERROR <why>"; exit 0 done, 2 stopped (the download so far is kept), 1 failed."""
    dest = Path(args.update_job).expanduser().resolve()
    inst = Installer()
    state = {'last': None}

    def say(line):
        try:
            print(line, flush=True)
        except (BrokenPipeError, OSError):
            inst.stop()

    def report(pct, text):
        text = (text or '').splitlines()[0] if text else ''
        phase = 'VERIFYING' if text.startswith('Checking') else 'DOWNLOADING' if text.startswith('Downloading') \
            else 'STARTING'
        line = 'PROGRESS %d 1000 %s %s' % (max(0, min(1000, int((pct or 0) * 10))), phase, text)
        if line != state['last']:
            state['last'] = line
            say(line)

    _watch(inst, args)
    try:
        why = _update_off(dest)
        if why:
            raise ValueError('No update here: %s.' % why)
        ini = configparser.ConfigParser(interpolation=None)
        ini.read(_update_ini(dest), encoding='utf-8')
        sec = ini['update'] if ini.has_section('update') else {}
        part = {'name': sec.get('name', ''), 'url': sec.get('url', ''), 'sha256': sec.get('sha256', ''),
                'bytes': int(sec.get('bytes', '0') or 0)}
        version = sec.get('version', '')
        if not (part['name'] and part['url'] and part['bytes'] > 0 and _version_parts(version) >
                _version_parts(VERSION)):
            raise ValueError('No newer version was found.')
        image = running_image()
        if not os.access(image.parent, os.W_OK) or not os.access(image, os.W_OK):
            raise ValueError('%s cannot be replaced here (no permission to write to %s).' % (image.name,
                                                                                           image.parent))
        if free_space(image.parent) < part['bytes'] * 2 + 50_000_000:
            raise ValueError('It needs %.0f MB of free space in %s.' % (part['bytes'] * 2 / 1e6, image.parent))
        (dest / 'data' / 'logs').mkdir(parents=True, exist_ok=True)
        inst.log_file = (dest / 'data' / 'logs' / time.strftime('update-%Y%m%d-%H%M%S.log')).open('w',
                                                                                                encoding='utf-8')
        inst.log('Halo 2 Recomp %s: version %s (%s) in place of %s' % (VERSION, version, part['url'], image))
        report(0, 'Starting')
        cache = dest / 'data' / 'Downloads'
        inst._delta_part(part, image, cache, report, 0, 98)
        got = inst._download_part(part, cache, report, 0, 98)
        with got.open('rb') as f:
            head = f.read(11)
        if head[:4] != b'\x7fELF' or head[8:11] != b'AI\x02':
            raise ValueError('The download is not an AppImage.')
        report(99, 'Checking ' + part['name'])
        new = image.parent / ('.%s.new' % image.name)
        shutil.copyfile(got, new)
        os.chmod(new, (image.stat().st_mode & 0o777) | 0o755)
        with new.open('rb') as f:
            os.fsync(f.fileno())
        if inst.stopped:
            new.unlink()
            raise InterruptedError('stopped')
        os.replace(new, image)          # the running game keeps the old file open
        shutil.rmtree(got.parent, ignore_errors=True)
        inst.log('installed: %s is now version %s' % (image, version))
        say('DONE ' + version)
        return 0
    except InterruptedError:
        inst.log('stopped')
        return 2
    except Exception as e:      # noqa: BLE001 (any failure is shown in the menu)
        if inst.stopped:
            return 2
        why = str(e).splitlines()[0] if str(e) else type(e).__name__
        if isinstance(e, (urllib.error.URLError, ConnectionError, TimeoutError)):
            why = 'No connection to the download server (%s).' % why
        inst.log('failed: ' + why)
        say('ERROR ' + why)
        return 1
    finally:
        if args.cancel:
            try:
                os.unlink(args.cancel)
            except OSError:
                pass


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--install', metavar='FOLDER', help='install without a window (headless)')
    parser.add_argument('--iso', help='the Halo 2 disc image or folder')
    parser.add_argument('--mappack-iso', help='the Multiplayer Map Pack disc image or folder (optional)')
    parser.add_argument('--vista-iso', help='the Halo 2 for Windows Vista disc image or folder: Uplift and District '
                                            '(optional)')
    parser.add_argument('--no-menu', action='store_true', help='do not add Halo 2 to the application menu')
    parser.add_argument('--settings', metavar='FOLDER', help='Halo 2 Settings for the game installed in FOLDER')
    parser.add_argument('--textures', action='store_true', help='also install the hi-res texture pack (about '
                        '%.1f GB download)' % ((TEXTURES or {}).get('download', 0) / 1e9))
    parser.add_argument('--server', action='store_true', help='the server AppImage\'s Setup')
    parser.add_argument('--service', action='store_true', help='the server package\'s Setup (installs the service)')
    parser.add_argument('--textures-job', metavar='FOLDER', help=argparse.SUPPRESS)      # the game's F1 menu
    parser.add_argument('--textures-status', metavar='FOLDER', help=argparse.SUPPRESS)
    parser.add_argument('--update-check', metavar='FOLDER', help=argparse.SUPPRESS)      # the game's F1 menu
    parser.add_argument('--update-job', metavar='FOLDER', help=argparse.SUPPRESS)
    parser.add_argument('--parent', type=int, default=0, help=argparse.SUPPRESS)
    parser.add_argument('--cancel', help=argparse.SUPPRESS)
    args, _ = parser.parse_known_args()
    if args.textures_job:
        return textures_job(args)
    if args.textures_status:
        return textures_status(args)
    if args.update_check:
        return update_check(args)
    if args.update_job:
        return update_job(args)
    if args.settings:
        sys.modules.setdefault('setup', sys.modules['__main__'])     # settings_app.py imports this file as setup
        import settings_app
        return settings_app.main(Path(args.settings).expanduser().resolve())
    if args.server or args.service:
        set_mode('service' if args.service else 'server')
    if args.service:
        global SERVICE_DIR
        SERVICE_DIR = _service_dir()
    if args.install:
        return headless(args)
    if args.iso:
        os.environ['H2_GAME_ISO'] = str(Path(args.iso).expanduser().resolve())
    if args.mappack_iso:
        os.environ['H2_MAPPACK_ISO'] = str(Path(args.mappack_iso).expanduser().resolve())
    return gui(default_folder())


if __name__ == '__main__':
    sys.exit(main())
