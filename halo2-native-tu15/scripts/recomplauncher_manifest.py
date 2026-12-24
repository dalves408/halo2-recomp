"""The RecompLauncher manifest (recomplauncher.json) for the Halo 2 Recomp Windows release, and the SDK ZIP that carries
it (after Marvel vs. Capcom 2's recomplauncher_manifest.py).

    python scripts/recomplauncher_manifest.py --version 1.0.0 [--build build-release] [--out installer/Output]

writes Halo2-Recomp-v<version>-Windows-x64.zip (the game, its downloader, the importer, the settings program, Insignia
Setup, the updater, SDL3, the default key map and recomplauncher.json) and its .sha256.
Level 3 of the RecompLauncher guide: prepare (headless halo2_import --prepare). Only the disc is asked for: halo2_import
makes title update 1.5 from it with the patches/ in the ZIP.
The Inno Setup installer stays the choice for players who do not use the launcher.
"""
import argparse
import hashlib
import json
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA = '{install}/data'        # data beside the game: settings.ini, keymap.ini, saves, identity, logs (portable)

LINUX_APPIMAGE = 'Halo2-Recomp-x86_64.AppImage'

TU_PATCHES = ('default.xbe.tu15.h2p', 'downloader.xbe.tu15.h2p')

# The files in the ZIP: name in the ZIP <- name in the build folder (or the source tree, for keymap.ini).
PROGRAMS = {
    'halo2_recomp.exe': 'halo2_recomp.exe',
    'halo2_downloader.exe': 'halo2_downloader.exe',
    'halo2_import.exe': 'halo2_import.exe',
    'halo2_voices.exe': 'halo2_voices.exe',     # voice packs from another region's disc (config.exe GAMEPLAY)
    'halo2_mappack.exe': 'halo2_mappack.exe',   # the Map Pack disc's maps and videos (config.exe EXTRAS)
    'halo2_texture_download.exe': 'halo2_texture_download.exe',   # the hi-res texture pack (config.exe, F1 menu)
    'halo2_vista.exe': 'halo2_vista.exe',   # the Vista disc's Uplift and District (config.exe EXTRAS)
    'config.exe': 'Config.exe',
    'Halo2 Updater.exe': 'Halo2 Updater.exe',
    'SDL3.dll': 'SDL3.dll',
}


def manifest():
    def setting(identifier, label, key, choices, default, help_text=None):
        row = {
            'id': identifier, 'label': label,
            'choices': [{'label': name, 'set': {key: str(value)}} for name, value in choices],
            'defaults': {key: str(default)},
        }
        if help_text:
            row['help'] = help_text
        return row

    # The same settings as config.exe and the F1 menu, from the table both menus are built from
    # (lang/settings_table.json; src/settings_ui.c). Rows marked "launcher": false stay in the game's own menus.
    table = json.loads((ROOT / 'lang' / 'settings_table.json').read_text(encoding='utf-8'))
    language = [('English', 'en'), ('日本語', 'ja'), ('Deutsch', 'de'), ('Français', 'fr'), ('Español', 'es'),
                ('Italiano', 'it'), ('한국어', 'ko'), ('繁體中文', 'zh')]     # src/h2_lang.c's names and codes
    settings = []
    for row in table['settings']:
        if row.get('launcher', True) is False:
            continue
        if row['choices'] == 'toggle':
            choices = [('Off', 0), ('On', 1)]
        elif row['choices'] == 'language':
            choices = language
        else:
            choices = [(name, value) for name, value in row['choices']]
        help_text = row.get('launcher_help', row['help'])
        if row.get('next_start'):
            help_text += ' Takes effect at the next start.'
        settings.append(setting(row['id'], row.get('launcher_label', row['label']), row['ini'], choices,
                                row['default'], help_text))
    return {
        '$schema': 'https://recomplauncher.com/schema/recomplauncher.json',
        'format': 1,
        'name': 'Halo 2',
        'repo': 'dalves408/halo2-recomp',
        # The player's copy: the disc, as an image or a folder (the SDK's named input "game"; the old top-level
        # "game" block is deprecated).
        'inputs': [{
            'id': 'game',
            'role': 'game',
            'label': 'Your Halo 2 (USA, Europe; Spain; Germany) Xbox disc image, or the folder with its files (the one that holds default.xbe).',
            'help': 'A full Redump image or a trimmed XISO. Title update 1.5 is made from it.',
            'formats': [{'type': 'file', 'extensions': ['iso', 'xiso']}, {'type': 'folder'}],
            'check': {'file': 'default.xbe', 'xdvdfs': 'default.xbe'},
        }, {
        # The Halo 2 Multiplayer Map Pack disc, optional: halo2_import hands it to halo2_mappack after the game files
        # (maps into data\TDATA, the bonus videos into extras when the tick below is on). Left empty, the
        # --mappack= argument is left out (SETUP-INPUTS.md: an argument with an unavailable input is omitted).
            'id': 'dlc1',
            'label': 'Halo 2 Multiplayer Map Pack disc (optional): its image, or the folder with its files. Adds '
                     'Bonus, Killtacular and Maptacular, and the bonus videos if you tick them below.',
            'role': 'dlc',
            'optional': True,
            'formats': [{'type': 'file', 'extensions': ['iso', 'xiso']}, {'type': 'folder'}],
            'check': {'file': 'default.xbe', 'xdvdfs': 'default.xbe'},
        }],
        # Windows: the ZIP's program. Linux: the AppImage (the launcher unpacks it and starts its AppRun, which plays
        # from {install}/game_files; an .AppImage entry is rebound to the downloaded file's real name). The AppImage
        # carries this same file at its root (linux-game/appimage/build_appimage.sh).
        'start': {'program': ['halo2_recomp.exe', LINUX_APPIMAGE]},
        # The game files are the same for every release, so the step run after an update finds them in place
        # ("progress 1 Already built") and needs no disc: keeps_copy leaves --game= out when no copy is picked, and
        # halo2_import then only checks game_files (its .halo2-prepared stamp, written last).
        'prepare': {
            'program': ['halo2_import.exe', LINUX_APPIMAGE],     # AppRun --prepare runs usr/bin/halo2_import
            'args': ['--prepare', '--game={input:game}', '{install}/game_files', '--mappack={input:dlc1}'],
            'done': ['{install}/game_files/.halo2-prepared'],
            'keeps_copy': True,
            'label': 'Game files from your disc (brought to title update 1.5), and the Map Pack disc if given',
            'options': [{
                'id': 'mappack_videos',
                'label': "Also copy the Map Pack disc's bonus videos (about 2.8 GB)",
                'note': 'Only with the Map Pack disc. Config.exe (EXTRAS) and the F1 menu play them; Config.exe can '
                        'shrink them to H.264.',
                'args': ['--mappack-videos'],
                'default': False,
            }],
        },
        'config': [{
            'format': 'ini',
            'file': [{'path': DATA + '/settings.ini'}],
            'new': {key: value for row in settings for key, value in row['defaults'].items()},
        }],
        'settings': settings,
        'saves': [DATA + '/UDATA'],
        'folders': {
            'game': [{'path': '{install}/game_files'}],     # what prepare keeps from the disc (keeps_copy)
            'saves': [{'path': DATA + '/UDATA'}],
            'data': [{'path': DATA}],
            # The game's own log, one file per run, the last three kept (src/h2_diag.c). The launcher puts the newest
            # .log from here in the crash report a player sends.
            'logs': [{'path': DATA + '/logs'}],
            'downloads': [{'path': DATA + '/TDATA'}],
        },
        'actions': [
            {'id': 'open-saves', 'label': 'Open the save folder', 'open': 'saves'},
            {'id': 'open-data', 'label': 'Open the settings folder', 'open': 'data',
             'help': 'settings.ini and keymap.ini (also set by config.exe and F1 in the game), and the console identity '
                     'config.exe\'s XBOX LIVE tab saves (Identity).'},
            {'id': 'open-logs', 'label': 'Open the logs folder', 'open': 'logs',
             'help': 'One log per run, the last three kept. Attach the newest to a problem report.'},
            {'id': 'open-downloads', 'label': 'Open the downloaded content folder', 'open': 'downloads',
             'help': 'Map packs and other content the game downloaded from Xbox Live (Insignia).'},
        ],
        'exit_codes': {
            '2': 'The disc image or folder could not be found (or the game files need your disc again).',
            '3': 'That file is not an Xbox disc image.',
            '4': 'That is not a supported Halo 2 disc (USA, Europe; Spain; Germany).',
            '5': 'The disc image is damaged or incomplete.',
            '6': 'The game files could not be written to the install folder.',
            '7': "Title update 1.5 could not be made from your disc's files: the disc image may be damaged.",
            '8': 'That is not the Halo 2 Multiplayer Map Pack disc, or it could not be read. Pick it again, or '
                 'leave the Map Pack disc empty.',
            '9': 'The Map Pack disc image is damaged or incomplete.',
        },
        'looks': {'graphics': 'd3d11', 'lines': 480},
        'system': {'windows': {'version': '10', 'graphics': {'d3d11': '11_0'}}},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--version', required=True, help='release version, e.g. 1.0.0')
    parser.add_argument('--build', type=Path, default=ROOT / 'build-release')
    parser.add_argument('--out', type=Path, default=ROOT / 'installer' / 'Output')
    parser.add_argument('--json-only', action='store_true', help='print recomplauncher.json and exit')
    args = parser.parse_args()
    text = json.dumps(manifest(), indent=2) + '\n'
    if args.json_only:
        sys.stdout.write(text)
        return
    args.out.mkdir(parents=True, exist_ok=True)
    archive = args.out / f'Halo2-Recomp-v{args.version}-Windows-x64.zip'
    with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED) as package:
        for name, source in PROGRAMS.items():
            package.write(args.build / source, name)
        package.write(ROOT / 'keymap.ini', 'keymap.ini')
        # the shader starter list (installer/shader_keys.bin, recorded in play): built in the background at the
        # first start instead of mid-level (src/gpu/d3d11_backend.c). Shipped, never committed.
        if (ROOT / 'installer' / 'shader_keys.bin').is_file():
            package.write(ROOT / 'installer' / 'shader_keys.bin', 'shader_keys.bin')
        # the bots' starter memory: copied to data\bot_memory per map when a PC has none (src/h2_bot.c mem_seed)
        for path in sorted((ROOT / 'installer' / 'bot_starter').glob('*.txt')):
            package.write(path, f'bot_starter/{path.name}')
        # title update 1.5 made from the disc when the player has none (halo2_import.c; scripts/convert_tu_patches.py)
        for name in TU_PATCHES:
            package.write(ROOT / 'installer' / 'patches' / name, f'patches/{name}')
        # the System Link dedicated server: halo2_recomp.exe -server (or h2server.exe in a terminal) keeps all its
        # data in server\, never in the player's data\ (src/h2_layout.h); its web page and first profile ship there
        if (args.build / 'h2server.exe').is_file():
            package.write(args.build / 'h2server.exe', 'h2server.exe')
        package.write(ROOT / 'src' / 'webui' / 'index.html', 'server/webui/index.html')
        package.write(ROOT / 'linux-server' / 'docker' / 'profile-template' / 'profile', 'server/profile-template/profile')
        package.writestr('recomplauncher.json', text)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    archive.with_suffix('.zip.sha256').write_text(f'{digest}  {archive.name}\n')
    print(f'RecompLauncher ZIP: {archive}\nSHA-256: {digest}')


if __name__ == '__main__':
    main()
