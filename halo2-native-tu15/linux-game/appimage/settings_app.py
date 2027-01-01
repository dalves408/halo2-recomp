"""settings_app.py - Halo 2 Settings: the Linux game's config.exe (native/config/config.c).

The AppImage opens it with --settings, from its own entry in the application menu ("Halo 2 Settings"; the user,
2026-12-22, after NHL Hitz Pro's). The same eight tabs as Windows, drawn in the same look (src/halo_ui.c), over the
files the Linux game reads:

  <install>/settings.txt       the F1 menu's settings, one name=value a line (android/app_menu.c)
  <install>/data/keymap.ini    the keys, over the install's own keymap.ini (src/keybinds.c)
  <install>/data/Identity      the Xbox Live tab (h2_identity.py)
  <install>/data, textures     the discs' maps, the videos and the texture pack (the same tools Setup runs)

It is never added to Steam: only the game is (the user, 2026-12-22). setup.py imports it; nothing here runs in Setup."""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import urllib.parse

import setup as S           # the AppImage's Setup: its tools, disc checks and file dialogs

# ---- src/halo_ui.c's colours ----
BG_TOP, BG_MID, BG_BOT = (14, 52, 104), (8, 33, 72), (3, 13, 32)
BAND, BAND_EDGE, PANEL, EDGE = '#103e7a', '#468cd6', '#061836', '#265c9c'
LIT, LIT_EDGE, WHITE, TEXT = '#144a8c', '#82ceff', '#f2f6fb', '#d2e0f0'
DIM, CYAN, YELLOW, ORANGE = '#7896ba', '#82ceff', '#ecd660', '#f7941d'
LISTEN, OFF_TEXT, FINE, BOX, ROW = '#462806', '#5c7494', '#bed6f0', '#051428', '#082044'
GOOD, BAD = '#7cdc8c', '#ff8c78'
BASE_W, BASE_H = 1260, 880

TABS = ['DISPLAY', 'GRAPHICS', 'GAMEPLAY', 'NETWORK', 'AUDIO', 'CONTROLLER', 'XBOX LIVE', 'CONTROLS', 'EXTRAS']
DISPLAY, GRAPHICS, GAMEPLAY, NETWORK, AUDIO, PAD, LIVE, CONTROLS, EXTRAS = range(9)
PAGES = {   # config.c's PAGE_TITLE, PAGE_ABOUT
    DISPLAY: ('Display', 'How the game fills your screen.'),
    GRAPHICS: ('Graphics', 'Picture quality and smoothness.'),
    GAMEPLAY: ('Gameplay', 'The view, the HUD and the language.'),
    NETWORK: ('Network', 'Playing with others over System Link.'),
    AUDIO: ('Audio', "Volume, speakers and the room's echo."),
    PAD: ('Controller', 'Which button does what while you play.'),
}
LANG = ['en', 'ja', 'de', 'fr', 'es', 'it', 'ko', 'zh']                 # src/h2_lang.h's order
LANG_NAMES = ['English', '\u65e5\u672c\u8a9e', 'Deutsch', 'Fran\u00e7ais', 'Espa\u00f1ol', 'Italiano',
              '\ud55c\uad6d\uc5b4', '\u7e41\u9ad4\u4e2d\u6587']
ONOFF = [(0, 'Off'), (1, 'On')]
PAD_BUTTONS = list(enumerate(['A', 'B', 'X', 'Y', 'LB', 'RB', 'LT', 'RT', 'Left stick click',
                              'Right stick click', 'D-pad up', 'D-pad down', 'D-pad left', 'D-pad right', 'BACK', 'START']))
PAD_HELP = ("The button that does this while you play. Changing one here replaces the profile's Button Layout. On"
            " PlayStation, A is Cross, B Circle, X Square and Y Triangle.")
WIDE_HELP = 'Widens the 3D view; the HUD and menus keep their shape. Online with Xbox consoles it shows at most 16:9, as an Xbox does.'
AA_HELP = 'SMAA smooths jagged edges at little cost.'
VOLUME = [(v, '%d%%' % v) for v in range(0, 101, 10)]

# name (settings.txt), label, choices, default, help, taken at the game's next start. linux_menu.c's words, so its
# translations; the ranges are android/app_menu.c's.
ROWS = {
    DISPLAY: [
        ('resolution', 'Resolution', [(1, 'Match display'), (0, '1x'), (3, '2x'), (5, '3x'), (7, '4x'), (9, '5x')], 1,
         "Match display draws at the screen's own height (Steam Deck: 1.67x). 1x, the Xbox's 480 lines, is the "
         "lightest; up to 5x is sharper than the screen, for fast GPUs.", 0),
        ('fullscreen', 'Full screen', ONOFF, 1,
         'The game fills the screen, or runs in a window. F11 or Alt+Enter switch too.', 0),
        ('vsync', 'VSync', ONOFF, 1, "Waits for the monitor's refresh, so the picture doesn't tear.", 0),
        ('widescreen', 'Widescreen', [(0, 'Off (4:3)'), (1, 'Auto (monitor)'), (2, '16:9'), (3, '16:10'),
                                      (4, '21:9')], 1, WIDE_HELP, 1),
        ('borders', 'Borders', ONOFF, 1,
         "Fills the space that would be black when the picture's shape is not the screen's. For a picture of your own, see README.txt in the game's borders folder.", 0),
        ('frame_rate', 'Frame rate', [(2, 'Auto'), (1, '60 fps'), (0, '30 fps')], 2,
         "Auto plays at 60 fps and drops to 30 if this PC can't keep up. 30 fps is the Xbox's speed and the "
         "lightest on battery.", 0),
        ('cutscene_fill', 'Full-screen cutscenes', ONOFF, 1,
         "Cutscenes fill the screen instead of showing the black bars of the Xbox's widescreen picture.", 0)],
    GRAPHICS: [
        ('hires_textures', 'Hi-res textures', ONOFF, 1,
         'The hi-res texture pack, when it is in the install folder (textures/).', 0),
        ('aa', 'Anti-aliasing', [(0, 'Off'), (1, 'SMAA')], 0, AA_HELP, 0),
        ('anisotropy', 'Anisotropic filter', [(1, 'Off'), (2, '2x'), (4, '4x'), (8, '8x'), (16, '16x')], 1,
         'Keeps textures sharp at steep angles, like floors and roads in the distance.', 0),
        ('smooth_motion', 'Smooth motion', ONOFF, 1,
         "Draws in-between frames, so the game's 30 updates a second move at 60.", 0),
        ('motion_blur', 'Motion blur', ONOFF, 0, 'The blur when turning quickly.', 0),
        ('draw_distance', 'Draw distance', [(100, '100%'), (150, '150%'), (200, '200%'), (250, '250%'),
                                            (300, '300%')], 100,
         "How far away people, vehicles and objects stay drawn and detailed. The game's own is 100%; Xbox Live games "
         "always use it.", 0)],
    GAMEPLAY: [
        ('fov', 'Field of view', [(v, '%d\u00b0' % v) for v in range(60, 121, 5)], 70,
         "How wide the view is in first person. The Xbox's is 70.", 0),
        ('center_crosshair', 'Centred crosshair', ONOFF, 1,
         "The crosshair in the middle of the screen instead of the Xbox's lower position.", 0),
        ('button_prompts', 'Button prompts',
         [(0, 'Match device'), (1, 'Xbox'), (2, 'PlayStation 4'), (5, 'PlayStation 5'), (3, 'Switch Pro'),
          (6, 'Joy-Con'), (4, 'Keyboard')], 0,
         "The buttons shown in the game's text and the controller pictures. Match device follows what you used last.",
         0),
        ('touch_gear', 'Touch gear', ONOFF, 1,
         'On a touchscreen: a tap shows a gear in the top right corner for 3 seconds; tap it to open this menu.', 0),
        ('language', 'Language', list(enumerate(LANG_NAMES)), 0,
         "The game's text and this menu. The menu changes at once, the game's text the next time the game starts. "
         "The voices are your disc's own.", 1)],
    NETWORK: [
        ('xlinkkai', 'XLink Kai', ONOFF, 1,
         'Also plays System Link through XLink Kai when it runs on this PC: sign in to Kai and join a Halo 2 arena. '
         'Off keeps System Link on your own network.', 1),
        ('public_server', 'Public server', ONOFF, 1,
         "Lists USA West Slayer, the public online server, in System Link's Available Games.", 0),
        ('syslink_consoles', 'System Link', [(0, 'Recomp players'), (1, 'Xbox and xemu')], 0,
         "Xbox and xemu also finds real Xbox consoles and xemu on your network. It needs your console's identity "
         "(the XBOX LIVE tab), and the game asks for your password once.", 1)],
    AUDIO: [
        ('speakers', 'Speakers', [(0, 'Stereo'), (1, 'Headphones (3D)'), (2, '5.1 surround')], 0,
         'Headphones places the sound all around you; 5.1 sends six channels to a surround system. The game pans sounds front and back from its next start.', 1),
        ('reverb', 'Room reverb', ONOFF, 1,
         'The echo of the room you are in, which the game asks for and the Xbox made in its sound chip.', 0),
        ('vol_master', 'Master volume', VOLUME, 100, "All of the game's sound.", 0),
        ('vol_music', 'Music', VOLUME, 100, 'The soundtrack, in missions and cutscenes.', 0),
        ('vol_dialogue', 'Dialogue', VOLUME, 100, "Cortana, the Marines, the Covenant and the cutscenes' voices.", 0),
        ('vol_effects', 'Effects', VOLUME, 100, 'Weapons, explosions, vehicles, footsteps and the menus.', 0),
        ('vol_ambient', 'Ambient', VOLUME, 100, 'Wind, water, machinery and other background sound.', 0),
        ('mic_mode', 'Microphone', [(0, 'Off'), (1, 'Always on'), (2, 'Push to talk')], 0,
         'Always on: others hear you when you speak. Push to talk: only while you hold its key, or White on a controller.', 0),
        ('mic_volume', 'Microphone volume', [(v, '%d%%' % v) for v in range(25, 301, 25)], 100,
         'How loud the other players hear you.', 0),
        ('mic_auto', 'Automatic microphone level', ONOFF, 1,
         'Brings a quiet or a loud voice to the same level by itself.', 0),
        ('mic_noise', 'Noise reduction', [(0, 'Off'), (1, 'Low'), (2, 'Medium'), (3, 'High')], 2,
         'Keeps fans, hum and other background noise out while you are not speaking. High needs a louder voice.', 0)],
    PAD: [
        ('pad_jump', 'Jump', PAD_BUTTONS, 0, PAD_HELP, 0),
        ('pad_melee', 'Melee attack', PAD_BUTTONS, 1, PAD_HELP, 0),
        ('pad_action', 'Reload / action', PAD_BUTTONS, 2, PAD_HELP, 0),
        ('pad_switch', 'Switch weapon', PAD_BUTTONS, 3, PAD_HELP, 0),
        ('pad_grenade_type', 'Switch grenade', PAD_BUTTONS, 4, PAD_HELP, 0),
        ('pad_light', 'Flashlight', PAD_BUTTONS, 5, PAD_HELP, 0),
        ('pad_fire', 'Fire weapon', PAD_BUTTONS, 7, PAD_HELP, 0),
        ('pad_grenade', 'Grenade / left weapon', PAD_BUTTONS, 6, PAD_HELP, 0),
        ('pad_crouch', 'Crouch', PAD_BUTTONS, 8, PAD_HELP, 0),
        ('pad_zoom', 'Zoom', PAD_BUTTONS, 9, PAD_HELP, 0),
        ('pad_score', 'Multiplayer score', PAD_BUTTONS, 14, PAD_HELP, 0),
        ('pad_pause', 'Pause', PAD_BUTTONS, 15, PAD_HELP, 0),
        ('pad_sticks', 'Thumbsticks', [(0, 'As in the profile'), (1, 'Left moves, right looks'), (2, 'Right moves, left looks')], 0,
         "As in the profile follows Halo 2's own Thumbsticks setting. The other two set it here instead, for every controller.", 0)],
    CONTROLS: [
        ('mouse_aim', 'Mouse aim', ONOFF, 1, '', 0),
        ('mouse_sens', 'Mouse sensitivity', [(v, '%d%%' % v) for v in (25, 50, 75, 100, 125, 150, 200, 250, 300, 400,
                                                                      500)], 100, '', 0),
        ('mouse_invert', 'Invert mouse', ONOFF, 0, '', 0),
        ('crouch_toggle', 'Crouch', [(0, 'Hold'), (1, 'Toggle')], 0, '', 0),
        ('zoom_hold', 'Zoom', [(0, 'Toggle'), (1, 'Hold')], 0, '', 0),
        ('vibration', 'Controller vibration', ONOFF, 1, '', 0),
        ('gyro_aim', 'Gyro aim', [(0, 'Off'), (1, 'Always'), (2, 'While zoomed')], 0, '', 0),
        ('gyro_sens', 'Gyro sensitivity', [(v, '%d%%' % v) for v in (25, 50, 75, 100, 125, 150, 200, 250, 300, 400,
                                                                     500)], 100, '', 0),
        ('gyro_invert_x', 'Invert gyro left and right', ONOFF, 0, '', 0),
        ('gyro_invert_y', 'Invert gyro up and down', ONOFF, 0, '', 0)],
}

# ---- src/keybinds.c ----
CONTROL = ['dpad_up', 'dpad_down', 'dpad_left', 'dpad_right', 'start', 'back', 'left_thumb', 'right_thumb', 'a', 'b',
           'x', 'y', 'black', 'white', 'left_trigger', 'right_trigger', 'left_stick_up', 'left_stick_down',
           'left_stick_left', 'left_stick_right', 'right_stick_up', 'right_stick_down', 'right_stick_left',
           'right_stick_right', 'grenade', 'left_weapon', 'reload', 'action', 'switch_weapon', 'dual_wield',
           'zoom_out', 'mic_toggle', 'talk']
NXBOX, GRENADE, LEFTGUN, RELOAD, ACTION, SWITCH, DUAL, ZOOMOUT, MIC, TALK = 24, 24, 25, 26, 27, 28, 29, 30, 31, 32
MAXKEYS, SLOTS = 4, 3
ACTIONS = [     # section, label, what it does while dual wielding, 1 = single wield only, control
    ('Movement', 'Forward', None, 0, 16), (None, 'Backward', None, 0, 17), (None, 'Strafe left', None, 0, 18),
    (None, 'Strafe right', None, 0, 19), ('Look (without a mouse)', 'Look up', None, 0, 20),
    (None, 'Look down', None, 0, 21), (None, 'Look left', None, 0, 22), (None, 'Look right', None, 0, 23),
    ('Combat', 'Fire weapon', 'right weapon', 0, 15), (None, 'Throw grenade', None, 1, GRENADE),
    (None, 'Fire left weapon', 'dual wield', 0, LEFTGUN), (None, 'Switch grenade', None, 0, 12),
    (None, 'Melee attack', None, 0, 9), (None, 'Reload', None, 0, RELOAD), (None, 'Switch weapon', None, 0, SWITCH),
    (None, 'Dual wield', None, 1, DUAL), (None, 'Next weapon', 'hold to dual', 0, 11),
    ('Actions', 'Jump', None, 0, 8), (None, 'Crouch', None, 0, 6), (None, 'Action / pick up', None, 0, ACTION),
    (None, 'Flashlight', None, 0, 13), (None, 'Zoom in', None, 0, 7), (None, 'Zoom out', None, 0, ZOOMOUT),
    (None, 'Multiplayer score', None, 0, 5), (None, 'Pause', None, 0, 4), ('Menus', 'Menu up', None, 0, 0),
    (None, 'Menu down', None, 0, 1), (None, 'Menu left', None, 0, 2), (None, 'Menu right', None, 0, 3),
    ('Voice chat', 'Microphone on / off', None, 0, MIC), (None, 'Push to talk', None, 0, TALK)]
SPLIT = 17
SHOWN = {'mouse1': 'Left Mouse', 'mouse2': 'Right Mouse', 'mouse3': 'Mid Mouse', 'mouse4': 'Mouse 4',
         'mouse5': 'Mouse 5', 'mwheelup': 'Wheel Up', 'mwheeldown': 'Wheel Down', 'backspace': 'Backspace',
         'tab': 'Tab', 'enter': 'Enter', 'return': 'Enter', 'capslock': 'Caps Lock', 'space': 'Space',
         'pageup': 'Page Up', 'pagedown': 'Page Down', 'end': 'End', 'home': 'Home', 'left': 'Left', 'up': 'Up',
         'right': 'Right', 'down': 'Down', 'insert': 'Insert', 'pause': 'Pause', 'numpadmultiply': 'Num *',
         'numpadadd': 'Num +', 'numpadsubtract': 'Num -', 'numpaddecimal': 'Num .', 'numpaddivide': 'Num /',
         'lshift': 'Left Shift', 'rshift': 'Right Shift', 'lctrl': 'Left Ctrl', 'rctrl': 'Right Ctrl',
         'lalt': 'Left Alt', 'ralt': 'Right Alt', 'semicolon': ';', 'equals': '=', 'comma': ',', 'minus': '-',
         'period': '.', 'slash': '/', 'grave': '`', 'leftbracket': '[', 'backslash': '\\', 'rightbracket': ']',
         'quote': "'", 'shift': 'Shift', 'ctrl': 'Ctrl', 'control': 'Ctrl', 'alt': 'Alt', 'delete': 'Delete',
         'escape': 'Esc', 'esc': 'Esc'}
KEYSYM = {'BackSpace': 'backspace', 'Tab': 'tab', 'ISO_Left_Tab': 'tab', 'Return': 'enter', 'KP_Enter': 'enter',
          'Caps_Lock': 'capslock', 'space': 'space', 'Prior': 'pageup', 'Next': 'pagedown', 'End': 'end',
          'Home': 'home', 'Left': 'left', 'Up': 'up', 'Right': 'right', 'Down': 'down', 'Insert': 'insert',
          'Pause': 'pause', 'KP_Multiply': 'numpadmultiply', 'KP_Add': 'numpadadd', 'KP_Subtract': 'numpadsubtract',
          'KP_Decimal': 'numpaddecimal', 'KP_Delete': 'numpaddecimal', 'KP_Separator': 'numpaddecimal',
          'KP_Divide': 'numpaddivide', 'KP_Insert': 'numpad0', 'KP_End': 'numpad1', 'KP_Down': 'numpad2',
          'KP_Next': 'numpad3', 'KP_Left': 'numpad4', 'KP_Begin': 'numpad5', 'KP_Right': 'numpad6',
          'KP_Home': 'numpad7', 'KP_Up': 'numpad8', 'KP_Prior': 'numpad9', 'Shift_L': 'lshift', 'Shift_R': 'rshift',
          'Control_L': 'lctrl', 'Control_R': 'rctrl', 'Alt_L': 'lalt', 'Alt_R': 'ralt', 'ISO_Level3_Shift': 'ralt',
          'semicolon': 'semicolon', 'colon': 'semicolon', 'equal': 'equals', 'plus': 'equals', 'comma': 'comma',
          'less': 'comma', 'minus': 'minus', 'underscore': 'minus', 'period': 'period', 'greater': 'period',
          'slash': 'slash', 'question': 'slash', 'grave': 'grave', 'asciitilde': 'grave',
          'bracketleft': 'leftbracket', 'braceleft': 'leftbracket', 'backslash': 'backslash', 'bar': 'backslash',
          'bracketright': 'rightbracket', 'braceright': 'rightbracket', 'apostrophe': 'quote', 'quotedbl': 'quote',
          'exclam': '1', 'at': '2', 'numbersign': '3', 'dollar': '4', 'percent': '5', 'asciicircum': '6',
          'ampersand': '7', 'asterisk': '8', 'parenleft': '9', 'parenright': '0'}


def key_name(keysym):
    """A Tk keysym as the key map's name, or None for one kept for the game (Esc, F1, F9, Delete) or unknown."""
    if len(keysym) == 1 and keysym.isascii() and keysym.isalnum():
        return keysym.upper()
    if keysym in KEYSYM:
        return KEYSYM[keysym]
    m = re.fullmatch(r'KP_(\d)', keysym)
    if m:
        return 'numpad' + m.group(1)
    m = re.fullmatch(r'F(\d+)', keysym)
    if m and 2 <= int(m.group(1)) <= 12 and m.group(1) != '9':
        return 'f' + m.group(1)
    return None


def key_shown(name):
    if not name:
        return ''
    low = name.lower()
    if low in SHOWN:
        return SHOWN[low]
    if re.fullmatch(r'numpad\d', low):
        return 'Num ' + low[-1]
    if re.fullmatch(r'f\d+', low):
        return 'F' + low[1:]
    return name.upper() if len(name) == 1 else name


# the Language row's help (src/settings_ui.c su_help): whether that language has a voice pack
LANG_NAMES = ('English', '\u65e5\u672c\u8a9e', 'Deutsch', 'Fran\u00e7ais', 'Espa\u00f1ol', 'Italiano', '\ud55c\uad6d\uc5b4', '\u4e2d\u6587')
VOICES_HAVE = ("The game's text, the campaign's voices and these menus: you have this language's voice pack. The menus "
               "change at once, the game at its next start.")
VOICES_NONE = ("The game's text and these menus. The campaign's voices stay as on your disc: a voice pack for this "
               "language can be added below.")


class KeyMap:
    """keymap.ini as src/keybinds.c reads and writes it."""

    def __init__(self, root):
        self.root = Path(root)
        self.keys = [[] for _ in CONTROL]
        self.load()

    def _read(self, path):
        seen, section = 0, 0
        try:
            text = path.read_text(encoding='utf-8', errors='replace')
        except OSError:
            return None
        for line in text.splitlines():
            line = line.strip()
            if not line or line[0] in ';#':
                continue
            if line[0] == '[':
                section = {'[keys]': 1, '[game]': 2}.get(line[:6].lower(), 0)
                continue
            if not section or '=' not in line:
                continue
            name, value = (p.strip() for p in line.split('=', 1))
            if name.lower() not in CONTROL:
                continue
            c = CONTROL.index(name.lower())
            if (section == 2) != (c >= NXBOX):
                continue
            seen |= 1 if c == GRENADE else 2 if c == 14 else 4 if c == RELOAD else 8 if c == TALK else 0
            self.keys[c] = [k.strip() for k in value.split(',') if k.strip() and k.strip().lower() != 'none'][:MAXKEYS]
        return seen

    def _migrate(self, seen):
        if seen & 1 or not seen & 2:
            return
        self.keys[GRENADE], self.keys[LEFTGUN], self.keys[14] = list(self.keys[14]), list(self.keys[14]), []

    def load_defaults(self):
        self.keys = [[] for _ in CONTROL]
        seen = self._read(self.root / 'keymap.ini') or 0
        self._migrate(seen)
        if not seen & 8:        # an install's key map from before voice chat
            used = {k.lower() for c in range(MIC) for k in self.keys[c]}
            self.keys[MIC], self.keys[TALK] = [[k] if k.lower() not in used else [] for k in ('M', 'V')]

    def load(self):
        self.load_defaults()
        defaults = [list(k) for k in self.keys]
        seen = self._read(self.root / 'data' / 'keymap.ini')
        if seen is None:
            return
        self._migrate(seen)
        if not seen & 4:        # from before MCC's separate keys (keybinds.c migrate_mcc)
            low = lambda c: [k.lower() for k in self.keys[c]]       # noqa: E731
            if low(10) == ['r', 'e']:
                self.keys[10] = []
            if low(11) == ['1', 'c', 'mwheelup']:
                self.keys[11] = ['mwheelup']
            used = {k.lower() for c in range(RELOAD) for k in self.keys[c]}
            for t in range(RELOAD, ZOOMOUT + 1):
                self.keys[t] = [k for k in defaults[t] if k.lower() not in used]
        if not seen & 8:        # from before voice chat
            used = {k.lower() for c in range(MIC) for k in self.keys[c]}
            for t in (MIC, TALK):
                self.keys[t] = [k for k in defaults[t] if k.lower() not in used]

    def save(self):
        path = self.root / 'data' / 'keymap.ini'
        path.parent.mkdir(parents=True, exist_ok=True)
        out = ['; Halo 2 keyboard and mouse layout (your copy, written by Halo 2 Settings and the F1',
               "; menu; the install's keymap.ini has the defaults and the list of key names).",
               '; Up to four keys per Xbox controller input, comma separated; "none" leaves',
               '; it unbound. Mouse buttons and the wheel count only while Mouse aim is on.', '', '[keys]']
        for c, name in enumerate(CONTROL):
            if c == NXBOX:
                out += ['', '[game]', '; grenade throws only while not dual wielding, left_weapon fires only while '
                        'dual wielding;', '; reload, action, switch_weapon, dual_wield and zoom_out each do only '
                        'their own job (as in MCC);',
                        '; voice chat: mic_toggle turns the microphone on or off, talk is held for push to talk']
            out.append('%s = %s' % (name, ', '.join(self.keys[c]) or 'none'))
        write_whole(path, '\n'.join(out) + '\n')

    def slot(self, action, slot):
        keys = self.keys[ACTIONS[action][4]]
        return keys[slot] if slot < len(keys) else None

    @staticmethod
    def may_share(a, b):
        if a == b:
            return False
        if a == LEFTGUN:
            a, b = b, a
        return b == LEFTGUN and a in (7, GRENADE)

    def clear(self, action, slot):
        keys = self.keys[ACTIONS[action][4]]
        if slot < len(keys):
            del keys[slot]

    def clear_all(self):
        self.keys = [[] for _ in CONTROL]

    def bind(self, action, slot, name):
        """Binds the key; returns the action it was taken from, or None."""
        target, taken = ACTIONS[action][4], None
        for c in range(len(CONTROL)):
            if self.may_share(c, target):
                continue
            for k in range(len(self.keys[c]) - 1, -1, -1):
                if self.keys[c][k].lower() != name.lower():
                    continue
                if c != target:
                    taken = next((i for i, a in enumerate(ACTIONS) if a[4] == c), taken)
                elif k < slot:
                    slot -= 1
                del self.keys[c][k]
        keys = self.keys[target]
        if slot < len(keys):
            keys[slot] = name
        else:
            if len(keys) >= MAXKEYS:
                keys.pop()
            keys.append(name)
        return taken


def write_whole(path, text):
    tmp = path.with_name(path.name + '.tmp')
    tmp.write_text(text, encoding='utf-8')
    os.replace(tmp, path)


class Settings:
    """settings.txt: the values this window knows are changed, every other line stays."""

    def __init__(self, root):
        self.path = Path(root) / 'settings.txt'
        self.values = {r[0]: r[3] for rows in ROWS.values() for r in rows}
        self.kept = []
        have = S.voice_packs(root)              # a game from another region's disc starts in its language
        if have and 0 not in have:
            self.values['language'] = have[0]
        self.load()
        self.read = dict(self.values)           # save() writes only what was changed here since

    def load(self):
        try:
            lines = self.path.read_text(encoding='utf-8', errors='replace').splitlines()
        except OSError:
            return
        for line in lines:
            name, eq, value = line.partition('=')
            if not eq:
                continue
            if name in self.values:
                try:
                    v = int(value)
                except ValueError:
                    continue
                if name == 'resolution':        # as app_menu_boot reads older files
                    v = int(v > 100) if v >= 100 else v + 1 if v >= 2 and not v & 1 else v
                self.values[name] = v
            else:
                self.kept.append(line)

    def defaults(self):
        for rows in ROWS.values():
            for r in rows:
                self.values[r[0]] = r[3]

    def save(self):
        # the game's own menu may have saved while this window was open: its changes stay, but for the rows changed here
        mine, self.kept = {k: v for k, v in self.values.items() if v != self.read.get(k)}, []
        self.load()
        self.values.update(mine)
        self.read = dict(self.values)
        write_whole(self.path, '\n'.join(['%s=%d' % kv for kv in self.values.items()] + self.kept) + '\n')


# ---------------------------------------------------------------------------------------------------------------
# Jobs: the disc tools, the texture pack, the update, the videos; one at a time, read by a thread
# ---------------------------------------------------------------------------------------------------------------
class Job:
    def __init__(self, kind, argv, on_done):
        self.kind, self.on_done = kind, on_done
        self.permille, self.line, self.error, self.code = 0, '', '', None
        self.stopping = False
        self.messages = queue.Queue()
        self.proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                     errors='replace', env=own_env(argv), start_new_session=True)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.messages.put(line.rstrip('\r\n'))
        self.messages.put(self.proc.wait())

    def pump(self):
        """New output; True when something changed. on_done runs here, on the window's thread."""
        changed = False
        while True:
            try:
                m = self.messages.get_nowait()
            except queue.Empty:
                return changed
            changed = True
            if isinstance(m, int):
                self.code = m
                self.on_done(self)
                return True
            p = re.match(r'PROGRESS (\d+)(?: (\d+))? ?(.*)', m)
            if p and self.kind == 'encode':
                self.permille, self.line = int(p.group(1)) * 10, (p.group(2) or '') + p.group(3)
            elif p and p.group(2) and int(p.group(2)):
                self.permille = int(p.group(1)) * 1000 // int(p.group(2))
                words = p.group(3).split(' ', 1)
                self.line = words[1] if len(words) > 1 and words[0].isupper() else p.group(3)
            elif m.startswith('ERROR '):
                self.error = m[6:]

    def stop(self):
        self.stopping = True
        if self.code is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except OSError:
                pass


def own_env(argv):
    """Setup's own Python for its jobs, the player's environment for everything else."""
    return dict(os.environ) if argv and argv[0] == sys.executable else S.host_env()


def setup_job(*args):
    return [sys.executable, str(S.ROOT / 'setup.py')] + [str(a) for a in args]


# ---------------------------------------------------------------------------------------------------------------
# System Link through the desktop's firewall (linux-server/firewall_linux.c)
# ---------------------------------------------------------------------------------------------------------------
def firewall():
    """(tool, state): state 'open', 'closed', 'on' (ufw: its rules cannot be read without a password) or ''."""
    if shutil.which('firewall-cmd'):
        r = run_quiet(['firewall-cmd', '--state'])
        if r and r.returncode == 0:
            r = run_quiet(['firewall-cmd', '--query-port=30740/udp'])
            return 'firewalld', 'open' if r and r.returncode == 0 else 'closed'
    try:
        if re.search(r'^ENABLED=yes', Path('/etc/ufw/ufw.conf').read_text(), re.M):
            return 'ufw', 'on'
    except OSError:
        pass
    return '', ''


def run_quiet(argv):
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=8, env=S.host_env())
    except (OSError, subprocess.SubprocessError):
        return None


FW_RULE = {'firewalld': 'firewall-cmd --permanent --add-port=30740/udp && firewall-cmd --reload',
           'ufw': 'ufw allow 30740/udp'}


# ---------------------------------------------------------------------------------------------------------------
# The window
# ---------------------------------------------------------------------------------------------------------------
ICONS = {   # halo_ui.c's icon_shape on its 16 x 16 grid: l lines, o ellipses, a arcs (box, start, extent in degrees)
    DISPLAY: [('r', 1, 2, 15, 12), ('l', 3, 10, 6, 7, 8, 9, 11, 5, 13, 7), ('l', 8, 12, 8, 14.5),
              ('l', 4.5, 14.5, 11.5, 14.5)],
    GRAPHICS: [('l', 4, 2.5, 12, 2.5, 15, 6, 8, 14.5, 1, 6, 4, 2.5), ('l', 1, 6, 15, 6), ('l', 4, 2.5, 6, 6),
               ('l', 12, 2.5, 10, 6), ('l', 6, 6, 8, 14.5), ('l', 10, 6, 8, 14.5), ('l', 6, 6, 8, 2.5, 10, 6)],
    GAMEPLAY: [('o', 2.5, 2.5, 13.5, 13.5), ('l', 8, 0.5, 8, 5), ('l', 8, 11, 8, 15.5), ('l', 0.5, 8, 5, 8),
               ('l', 11, 8, 15.5, 8), ('o', 7.3, 7.3, 8.7, 8.7)],
    NETWORK: [('o', 6, 1, 10, 5), ('o', 1, 11, 5, 15), ('o', 11, 11, 15, 15), ('l', 7, 5, 4, 11), ('l', 9, 5, 12, 11),
              ('l', 5, 13, 11, 13)],
    AUDIO: [('l', 1, 6, 4, 6, 8, 2.5, 8, 13.5, 4, 10, 1, 10, 1, 6), ('a', 6.5, 5, 12, 11, -60, 120),
            ('a', 6, 2, 15, 14, -60, 120)],
    LIVE: [('o', 1, 1, 15, 15), ('o', 5, 1, 11, 15), ('l', 1, 8, 15, 8), ('a', 2, -2, 14, 6.5, 200, 140),
           ('a', 2, 9.5, 14, 18, 20, 140)],
    CONTROLS: [('r', 1, 4, 15, 12.5), ('l', 3.5, 6.5, 4, 6.5), ('l', 6.5, 6.5, 7, 6.5), ('l', 9.5, 6.5, 10, 6.5),
               ('l', 12.3, 6.5, 12.8, 6.5), ('l', 4.5, 10, 11.5, 10)],
    PAD: [('l', 4, 4, 12, 4, 14.5, 9, 15, 12.5, 13, 13.5, 10.5, 10.5, 5.5, 10.5, 3, 13.5, 1, 12.5, 1.5, 9, 4, 4),
               ('l', 3.5, 7.5, 6.5, 7.5), ('l', 5, 6, 5, 9), ('o', 10.3, 5.8, 11.7, 7.2),
               ('o', 11.8, 7.3, 13.2, 8.7)],
    EXTRAS: [('o', 1, 1, 15, 15), ('o', 6.5, 6.5, 9.5, 9.5), ('a', 3.5, 3.5, 12.5, 12.5, 60, 110)],
}


class App:
    def __init__(self, tk, root, dest):
        from tkinter import font as tkfont
        self.tk, self.root, self.dest, self.tkfont = tk, root, Path(dest), tkfont
        self.settings, self.keymap = Settings(dest), KeyMap(dest)
        self.words = {}
        try:
            for name in ('ui_strings.json', 'settings_app_strings.json'):
                for row in json.loads((S.ROOT / name).read_text(encoding='utf-8')):
                    self.words[row['en']] = row
        except (OSError, ValueError, KeyError):
            pass
        self.page, self.scale, self.hits, self.hover = DISPLAY, 1.0, [], None
        self.help_row, self.sel, self.listen, self.status = -1, None, False, ''
        self.job, self.job_note, self.update = None, {}, None
        self.calls = queue.Queue()          # from threads: run by tick, on the window's thread
        self.saved = self.state()
        self.fonts = {}
        self.fw = None
        self.pack_disc, self.vista_disc, self.pack_videos = '', '', True
        self.videos = []
        self.identity = None
        self.key_entry = None
        self.canvas = tk.Canvas(root, highlightthickness=0, bg='#030d20', width=BASE_W, height=BASE_H)
        self.canvas.pack(fill='both', expand=True)
        self.canvas.bind('<Configure>', lambda e: self.draw())
        self.canvas.bind('<Motion>', self.on_motion)
        self.canvas.bind('<Leave>', lambda e: self.set_hover(None))
        self.canvas.bind('<Button>', self.on_button)        # all of them: Tk 8.6 takes no <Button-8>
        root.bind('<Key>', self.on_key)
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.refresh_extras()
        threading.Thread(target=self.check_update, daemon=True).start()
        self.tick()

    # ---- text ----
    def t(self, s):
        lang = LANG[self.settings.values['language'] % 8]
        return self.words.get(s, {}).get(lang) or s

    def font(self, size, bold=False):
        px = -max(7, int(size * self.scale + 0.5))
        if (px, bold) not in self.fonts:
            self.fonts[px, bold] = self.tkfont.Font(root=self.root, family='DejaVu Sans', size=px,
                                                    weight='bold' if bold else 'normal')
        return self.fonts[px, bold]

    def p(self, v):
        return v * self.scale

    def text(self, x, y, s, size=15, fill=TEXT, bold=False, anchor='w', width=0, wrap=False):
        """Text at design coordinates; with a width it wraps, or ends in dots."""
        f = self.font(size, bold)
        if width and not wrap:
            room = self.p(width)
            while size > 10 and f.measure(s) > room:
                size -= 1
                f = self.font(size, bold)
            if f.measure(s) > room:
                while s and f.measure(s + '\u2026') > room:
                    s = s[:-1]
                s += '\u2026'
        return self.canvas.create_text(self.p(x), self.p(y), text=s, font=f, fill=fill, anchor=anchor,
                                       width=self.p(width) if wrap else 0)

    def wrapped(self, x, y, w, h, s, size=13, fill=FINE, bold=False):
        """Wrapped text from its top left corner, in a smaller size when it does not fit the height."""
        while True:
            item = self.text(x, y, s, size, fill, bold, anchor='nw', width=w, wrap=True)
            box = self.canvas.bbox(item)
            if size <= 9 or not box or box[3] - box[1] <= self.p(h):
                return (box[3] / self.scale) if box else y
            self.canvas.delete(item)
            size -= 1

    # ---- shapes (halo_ui.c) ----
    def chamfer(self, x0, y0, x1, y1, c, fill, edge, width=1):
        pts = [x0 + c, y0, x1, y0, x1, y1 - c, x1 - c, y1, x0, y1, x0, y0 + c]
        return self.canvas.create_polygon([self.p(v) for v in pts], fill=fill, outline=edge, width=width)

    def button(self, x0, y0, x1, y1, label, action, lit=False, enabled=True):
        key = ('b', label, int(x0), int(y0))
        hot = enabled and self.hover == key
        self.chamfer(x0, y0, x1, y1, 8, LIT if lit or hot else PANEL, LIT_EDGE if lit or hot else EDGE)
        self.text((x0 + x1) / 2, (y0 + y1) / 2, self.t(label), 14, WHITE if enabled else OFF_TEXT, True, 'center',
                  x1 - x0 - 16)
        if enabled:
            self.hit(x0, y0, x1, y1, key, action)

    def hit(self, x0, y0, x1, y1, key, action):
        self.hits.append((self.p(x0), self.p(y0), self.p(x1), self.p(y1), key, action))

    def field(self, x0, y0, x1, y1, text, placeholder, action=None):
        key = ('f', int(x0), int(y0))
        self.chamfer(x0, y0, x1, y1, 6, '#041024', CYAN if action and self.hover == key else EDGE)
        self.text(x0 + 12, (y0 + y1) / 2, text or self.t(placeholder), 13, TEXT if text else DIM, width=x1 - x0 - 24)
        if action:
            self.hit(x0, y0, x1, y1, key, action)

    def section(self, x0, y, x1, label):
        self.text(x0, y, self.t(label), 14, CYAN, True)
        w = self.font(14, True).measure(self.t(label)) / self.scale
        self.canvas.create_line(self.p(x0 + w + 12), self.p(y), self.p(x1), self.p(y), fill=EDGE)

    def checkbox(self, x, y, label, on, action):
        key = ('c', label)
        self.chamfer(x, y - 10, x + 20, y + 10, 4, LIT if on else '#041024', CYAN if self.hover == key else EDGE)
        if on:
            self.canvas.create_line([self.p(v) for v in (x + 5, y, x + 9, y + 5, x + 16, y - 6)], fill=WHITE,
                                    width=max(1, self.p(2)))
        self.text(x + 30, y, self.t(label), 13, TEXT)
        self.hit(x, y - 12, x + 420, y + 12, key, action)

    def progress(self, x0, y0, x1, y1, permille, text, colour=WHITE):
        self.chamfer(x0, y0, x1, y1, 6, BOX, EDGE)
        w = (x1 - x0 - 4) * max(0, min(1000, permille)) / 1000
        if w > 1:
            self.canvas.create_rectangle(self.p(x0 + 2), self.p(y0 + 2), self.p(x0 + 2 + w), self.p(y1 - 2),
                                         fill='#1e60a8', outline='')
        self.text((x0 + x1) / 2, (y0 + y1) / 2, text, 12, colour, anchor='center', width=x1 - x0 - 16)

    def icon(self, page, cx, cy, size, width, colour):
        def at(v):
            return [self.p((cx if i % 2 == 0 else cy) + (n - 8) * size / 16) for i, n in enumerate(v)]
        w = max(1, self.p(width))
        for kind, *v in ICONS[page]:
            if kind == 'l':
                self.canvas.create_line(at(v), fill=colour, width=w, capstyle='round', joinstyle='round')
            elif kind == 'r':
                self.canvas.create_rectangle(at(v), outline=colour, width=w)
            elif kind == 'o':
                self.canvas.create_oval(at(v), outline=colour, width=w)
            else:
                self.canvas.create_arc(at(v[:4]), start=v[4], extent=v[5], style='arc', outline=colour, width=w)

    # ---- drawing ----
    def draw(self):
        c = self.canvas
        w, h = max(c.winfo_width(), 300), max(c.winfo_height(), 200)
        self.scale = min(w / BASE_W, h / BASE_H)
        self.w, self.h = w / self.scale, h / self.scale
        c.delete('all')
        self.hits = []
        steps = 48
        for i in range(steps):          # the blue ground: dark at the bottom
            f = i / (steps - 1)
            a, b, k = (BG_TOP, BG_MID, f * 2) if f < 0.5 else (BG_MID, BG_BOT, f * 2 - 1)
            c.create_rectangle(0, h * i / steps, w, h * (i + 1) / steps + 1, outline='',
                               fill='#%02x%02x%02x' % tuple(int(a[n] + (b[n] - a[n]) * k) for n in range(3)))
        W, H = self.w, self.h
        self.chamfer(16, 16, W - 16, 84, 22, BAND, BAND_EDGE, 2)
        self.text(48, 50, self.t('SETTINGS'), 30, WHITE, True)
        if self.page == CONTROLS:
            self.text(W - 40, 38, self.t('Single wield'), 13, YELLOW, anchor='e')
            self.text(W - 40, 60, self.t('Dual wield'), 13, ORANGE, anchor='e')
        self.button(W - 366, 30, W - 166, 70, 'REPORT A PROBLEM', self.report)
        tw = (W - 64) / len(TABS)
        for i, name in enumerate(TABS):
            x0, x1, key = 32 + i * tw, 32 + (i + 1) * tw - 6, ('t', i)
            on = self.page == i
            self.chamfer(x0, 96, x1, 138, 8, LIT if on else '#081e40', LIT_EDGE if on or self.hover == key
                         else '#183e6e')
            self.icon(i, x0 + 19, 117, 17, 1.5, WHITE if on else DIM)
            self.text(x0 + 34, 117, self.t(name), 13, WHITE if on else TEXT, True, width=x1 - x0 - 40)
            self.hit(x0, 96, x1, 138, key, lambda i=i: self.set_page(i))
        if self.page <= PAD:
            self.draw_rows()
        elif self.page == LIVE:
            self.draw_live()
        elif self.page == CONTROLS:
            self.draw_controls()
        else:
            self.draw_extras()
        if self.key_entry and self.page != LIVE:
            self.key_entry.place_forget()
        self.draw_footer()

    def choice(self, row):
        name, _, choices = row[:3]
        v = self.settings.values[name]
        return min(range(len(choices)), key=lambda i: abs(choices[i][0] - v))

    def hires(self):
        """'' installed, else what its row says."""
        if not (self.dest / 'textures').is_dir():
            return 'Not installed'
        return 'Update available' if S.TEXTURES and S.textures_older(self.dest) else ''

    def setting_row(self, x0, y, x1, h, row, i, size=16):
        name, label, choices = row[0], row[1], row[2]
        key = ('r', i)
        off = name == 'hires_textures' and self.hires() == 'Not installed'
        if self.hover and self.hover[0] in 'r<>' and self.hover[1] == i:
            self.chamfer(x0, y, x1, y + h, 6, ROW, ROW)
        self.text(x0 + 14, y + h / 2, self.t(label), size, OFF_TEXT if off else WHITE, width=(x1 - x0) * 0.52)
        bx0, bx1 = x0 + (x1 - x0) * 0.56, x1 - 6
        self.chamfer(bx0, y + 3, bx1, y + h - 3, 6, BOX, '#1a3860')
        value = self.t(choices[self.choice(row)][1])
        if name == 'hires_textures' and self.hires():
            value = self.t(self.hires())
        self.text((bx0 + bx1) / 2, y + h / 2, value, size - 1, OFF_TEXT if off else CYAN, True, 'center',
                  bx1 - bx0 - 64)
        if row[5]:
            self.text(x0 + 2, y + h / 2, '\u21bb', size - 2, DIM, anchor='w')
        self.hit(x0, y, x1, y + h, key, lambda: None)
        if off:
            return
        for side, xa, xb, d in (('<', bx0, bx0 + 32, -1), ('>', bx1 - 32, bx1, 1)):
            hk = (side, i)
            self.text((xa + xb) / 2, y + h / 2, '\u25c2' if d < 0 else '\u25b8', size + 2,
                      WHITE if self.hover == hk else DIM, True, 'center')
            self.hit(xa, y, xb, y + h, hk, lambda d=d: self.step(row, d))

    def draw_rows(self):
        rows, W, H = ROWS[self.page], self.w, self.h
        help_top = H - 84 - 190
        step = min(50, (help_top - 170) / len(rows))        # the AUDIO page has eleven
        for i, row in enumerate(rows):
            self.setting_row(48, 160 + i * step, 584, step - 6, row, i)
        box = (48, 160 + len(rows) * step + 14, 584, help_top - 14)
        if self.page == GRAPHICS and (self.hires() or (self.job and self.job.kind == 'textures')):
            older = self.hires() == 'Update available'
            self.job_panel(box, 'Hi-res texture pack',
                           'A newer version of the pack is ready to install.' if older else
                           "Not installed. Sharper textures for the whole game: a 3.8 GB download, 6.8 GB in the game "
                           "folder. If it stops, the next run resumes the download. The game's F1 menu can do the "
                           "same.", 'textures', 'UPDATE' if older else 'DOWNLOAD AND INSTALL', self.textures)
        if self.page == GAMEPLAY:       # the campaign's voices from another region's disc, by the Language row
            have = S.voice_packs(self.dest)
            if 'voices' not in self.job_note and have not in ([], [0]):
                self.job_note['voices'] = (self.t('Installed:') + ' ' + ', '.join(LANG_NAMES[i] for i in have), True)
            self.job_panel(box, 'Voice packs',
                           "The campaign's voices in another language, from your own Halo 2 disc of that region (about "
                           "3.5 GB each). The Language setting above then uses them.",
                           'voices', 'ADD FROM DISC...', self.add_voices)
        if self.page == NETWORK:
            if self.fw is None:
                self.fw = firewall()
            tool, state = self.fw
            if tool:
                note = {'open': 'System Link is allowed through the firewall.',
                        'closed': 'The firewall blocks System Link: other players and servers do not show up.',
                        'on': 'A firewall is on. If no games show up in System Link, allow the game here.'}[state]
                self.job_panel(box, 'System Link and the firewall', self.t(note) if state else '', 'firewall',
                               None if state == 'open' else 'ALLOW IN FIREWALL', self.allow_firewall)
        i = self.hover[1] if self.hover and self.hover[0] in 'r<>' else self.help_row
        self.chamfer(48, help_top, 584, H - 84, 12, '#05142e', EDGE)
        if 0 <= i < len(rows):
            title, text, later = rows[i][1], rows[i][4], rows[i][5]
            lang = self.settings.values['language'] % 8
            if rows[i][0] == 'language':
                have = lang in S.voice_packs(self.dest)
                if lang or not have:            # English is the game's own: the row's plain help
                    text = VOICES_HAVE if have else VOICES_NONE
            shared = [r[1] for r in rows if rows[i][0].startswith('pad_') and rows[i][0] != 'pad_sticks' and r is not rows[i]
                      and r[0] != 'pad_sticks' and self.settings.values[r[0]] == self.settings.values[rows[i][0]]]
            if shared:                          # a button with two actions says so
                text = self.t('This button also does: %s.') % self.t(shared[0])
        else:
            title, text, later = *PAGES[self.page], 0
        self.text(68, help_top + 26, self.t(title), 17, CYAN, True, width=496)
        self.wrapped(68, help_top + 48, 496, 100 if later else 128, self.t(text), 15, TEXT)
        if later:
            self.text(68, H - 84 - 22, '\u21bb  ' + self.t('Takes effect the next time the game starts.'), 13, YELLOW,
                      width=496)
        self.chamfer(612, 156, W - 48, H - 84, 22, '#05142e', EDGE)
        cx, cy, size = (612 + W - 48) / 2, (156 + H - 84) / 2 - 20, 210
        for r in (190, 165):
            self.canvas.create_oval(self.p(cx - r), self.p(cy - r), self.p(cx + r), self.p(cy + r), outline='#1a467e')
        for width, colour in ((14, '#0c2850'), (8, '#1a4e8c'), (3, CYAN)):
            self.icon(self.page, cx, cy, size, width, colour)
        self.text(cx, H - 124, self.t(PAGES[self.page][0]).upper(), 24, WHITE, True, 'center', W - 700)

        if self.page == NETWORK and self.settings.values['syslink_consoles']:
            # no Recomp server answers a game with the consoles' key (halo_ui.c ui_warn_box)
            x0, y0, x1, y1 = 624, 168, W - 60, 328
            self.chamfer(x0, y0, x1, y1, 12, '#482404', ORANGE, 2)
            self.text(x0 + 18, y0 + 22, self.t('PUBLIC SERVER HIDDEN'), 17, ORANGE, True, width=x1 - x0 - 36)
            self.wrapped(x0 + 18, y0 + 40, x1 - x0 - 36, y1 - y0 - 48, self.t(
                'System Link is set to Xbox and xemu, so USA West Slayer and other Recomp servers do not show up. For public server play, change it to Recomp players and restart the game.'), 15, WHITE, True)

    def job_panel(self, box, title, text, kind, label, action):
        x0, y0, x1, y1 = box
        if y1 - y0 < 100:
            return
        self.chamfer(x0, y0, x1, y1, 12, '#05142e', EDGE)
        self.text(x0 + 18, y0 + 24, self.t(title), 16, WHITE, True, width=x1 - x0 - 36)
        self.wrapped(x0 + 18, y0 + 44, x1 - x0 - 36, y1 - y0 - 100, self.t(text), 13)
        by = y1 - 48
        if self.job and self.job.kind == kind:
            self.button(x1 - 118, by, x1 - 16, by + 36, 'STOP', self.stop_job)
            self.progress(x0 + 18, by + 4, x1 - 130, by + 32, self.job.permille,
                          self.job.line or self.t('Working...'))
            return
        bw = 0
        if label:
            bw = 230
            self.button(x1 - 16 - bw, by, x1 - 16, by + 36, label, action, True, not self.job)
        note = self.job_note.get(kind)
        if note:
            self.wrapped(x0 + 18, by + 2, x1 - x0 - bw - 52, 36, self.t(note[0]), 12, GOOD if note[1] else BAD)

    def draw_controls(self):
        W, H = self.w, self.h
        rows_r = len(ACTIONS) - SPLIT + len(ROWS[CONTROLS]) + 4
        rh = min(30, (H - 76 - 156) / max(SPLIT + 3, rows_r))
        cw = (W - 64 - 28) / 2
        for col in range(2):
            x0, y = 32 + col * (cw + 28), 156
            x1, labw = x0 + cw, cw * 0.44
            sw = (cw - labw - 4 * SLOTS) / SLOTS
            for i in (range(SPLIT, len(ACTIONS)) if col else range(SPLIT)):
                section, label, dual, tone, _ = ACTIONS[i]
                if section:
                    self.section(x0, y + rh / 2, x1, section)
                    y += rh
                sel = self.sel and self.sel[0] == i
                if sel or (self.hover and self.hover[0] == 'k' and self.hover[1] == i):
                    self.chamfer(x0, y, x1, y + rh - 3, 6, '#0a2854' if sel else ROW, EDGE if sel else ROW)
                name = self.t(label)
                self.text(x0 + 8, y + (rh - 3) / 2, name, 13, YELLOW if tone else TEXT,
                          width=labw - 12 if not dual else labw * 0.62)
                if dual:
                    self.text(x0 + labw - 6, y + (rh - 3) / 2, self.t(dual), 10, ORANGE, anchor='e',
                              width=labw * 0.36)
                for s in range(SLOTS):
                    sx = x0 + labw + s * (sw + 4)
                    here = self.sel == (i, s)
                    listening = here and self.listen
                    self.chamfer(sx, y + 2, sx + sw, y + rh - 5, 4, LISTEN if listening else LIT if here else
                                 '#0a2650' if self.hover == ('k', i, s) else PANEL, ORANGE if listening else
                                 LIT_EDGE if here else '#183a66')
                    self.text(sx + sw / 2, y + (rh - 3) / 2, '...' if listening else
                              self.t(key_shown(self.keymap.slot(i, s))), 12, ORANGE if listening else WHITE,
                              anchor='center', width=sw - 6)
                    self.hit(sx, y, sx + sw, y + rh, ('k', i, s), lambda i=i, s=s: self.pick_slot(i, s))
                y += rh
            if col:
                self.section(x0, y + rh / 2, x1, 'Mouse')
                y += rh
                for n, row in enumerate(ROWS[CONTROLS]):
                    self.setting_row(x0, y, x1, rh - 2, row, 100 + n, 13)
                    y += rh

    # ---- XBOX LIVE (h2_identity.py; config.c draw_live) ----
    def ident(self):
        if self.identity is None:
            try:
                import h2_identity
                self.identity = h2_identity.Identity(self.dest)
                self.identity.load()
            except Exception as e:      # noqa: BLE001 (shown on the tab; the other tabs work)
                self.identity = False
                self.identity_error = '%s: %s' % (type(e).__name__, e)
        return self.identity

    def draw_live(self):
        W, idn = self.w, self.ident()
        self.wrapped(36, 148, W - 72, 48,
                     self.t("Play Halo 2 on Xbox Live through Insignia with your own Xbox console's identity and "
                            "account. Your console must already be registered with Insignia. Nothing is sent anywhere "
                            "until your EEPROM and hard-drive key are verified against your console's own BIOS."), 14)
        if not idn:
            self.wrapped(48, 230, W - 96, 60, self.identity_error, 14, BAD)
            return
        text, ok = idn.text, idn.verified()
        pw, ph = (W - 64 - 20) / 2, 218

        def panel(n, title):
            x, y = 32 + (n % 2) * (pw + 20), 204 + (n // 2) * (ph + 16)
            self.chamfer(x, y, x + pw, y + ph, 14, '#05142e', EDGE)
            self.text(x + 16, y + 24, self.t(title), 16, WHITE, True, width=pw - 32)
            return x + 16, y, x + pw - 16

        def status(x, y, x1, h, s):
            if s:
                self.wrapped(x, y, x1 - x, h, self.t(s), 13, status_colour(s))
        x, y, x1 = panel(0, "1. Your console's EEPROM")
        self.field(x, y + 44, x1 - 130, y + 80, text('eeprom'), 'eeprom.bin backed up from your console',
                   self.live_eeprom)
        self.button(x1 - 120, y + 44, x1, y + 80, 'BROWSE...', self.live_eeprom)
        status(x, y + 92, x1, 116, text('eeprom_status'))
        x, y, x1 = panel(1, "2. Your console's BIOS and MCPX boot ROM")
        self.wrapped(x, y + 40, x1 - x, 36,
                     self.t("Proof the EEPROM is a real console's. Read only to check it and make Halo 2's keys; the "
                            "BIOS and ROM are not copied or kept."), 13)
        self.button(x, y + 80, x + 300, y + 116, 'CHOOSE BIOS + MCPX ROM...', self.live_bios)
        status(x, y + 126, x1, 84, text('bios_status'))
        x, y, x1 = panel(2, '3. The hard-drive key')
        self.chamfer(x, y + 44, x1 - 230, y + 80, 6, '#041024', EDGE)
        self.place_key_entry(x + 8, y + 49, x1 - 238, y + 75)
        self.button(x1 - 220, y + 44, x1 - 120, y + 80, 'SHOW' if not self.key_shown() else 'HIDE', self.live_show)
        self.button(x1 - 110, y + 44, x1, y + 80, 'FROM FILE...', self.live_key_file)
        status(x, y + 92, x1, 116, text('key_status'))
        x, y, x1 = panel(3, '4. Your Xbox Live account')
        self.wrapped(x, y + 40, x1 - x, 34,
                     self.t("From a copy of your console's hard drive (or an xemu drive), or recovered from "
                            "Insignia."), 13)
        self.field(x, y + 80, x1 - 130, y + 116, text('drive'), "a copy of your console's hard drive",
                   self.live_drive)
        self.button(x1 - 120, y + 80, x1, y + 116, 'BROWSE...', self.live_drive)
        self.button(x1 - 260, y + ph - 48, x1, y + ph - 12,
                    'RECOVER FROM INSIGNIA...' if ok else 'RECOVER (LOCKED)', self.live_recover, False, ok)
        status(x, y + 126, x1 - 272, 84, text('drive_status'))
        by = 204 + 2 * ph + 16 + 14
        self.button(W - 272, by, W - 32, by + 40, 'SAVE IDENTITY' if ok else 'SAVE (LOCKED)', self.live_save, ok, ok)
        status(36, by + 6, W - 290, 34, text('status'))

    def place_key_entry(self, x0, y0, x1, y1):
        if not self.key_entry:
            self.key_var = self.tk.StringVar()
            self.key_entry = self.tk.Entry(self.canvas, textvariable=self.key_var, show='\u2022', bg='#041024',
                                           fg=TEXT, insertbackground=WHITE, relief='flat', highlightthickness=0)
            self.key_var.trace_add('write', lambda *a: self.live_key())
            self.fill_key()
        self.key_entry.configure(font=self.font(14))
        self.key_entry.place(x=self.p(x0), y=self.p(y0), width=self.p(x1 - x0), height=self.p(y1 - y0))

    def key_shown(self):
        return bool(self.key_entry) and not self.key_entry.cget('show')

    def live_show(self):
        self.key_entry.configure(show='\u2022' if self.key_shown() else '')

    def live_key(self):
        if not self.filling:
            self.identity.set_key(self.key_var.get())
            self.root.after_idle(self.draw)

    filling = False

    def fill_key(self):
        """The masked field shows the key the identity has (saved, from a file, or out of the EEPROM)."""
        if self.key_entry and self.identity and self.key_var.get() != (self.identity.key_text or ''):
            self.filling = True
            self.key_var.set(self.identity.key_text or '')
            self.filling = False

    def live_said(self, result):
        """What config.exe says in a message box."""
        from tkinter import messagebox
        if getattr(result, 'text', ''):
            {'error': messagebox.showerror, 'warning': messagebox.showwarning}.get(
                getattr(result, 'kind', 'info'), messagebox.showinfo)('Halo 2', self.t(result.text), parent=self.root)

    def browse(self, title, kinds=None):
        return pick_file(self.root, self.t(title), kinds)

    def live_eeprom(self):
        path = self.browse("Your console's EEPROM (eeprom.bin)")
        if path:
            self.identity.set_eeprom(path)

    def live_bios(self):
        bios = self.browse("Your console's BIOS")
        mcpx = self.browse("Your console's MCPX boot ROM (512 bytes)") if bios else ''
        if bios and mcpx:
            self.root.configure(cursor='watch')         # up to 1.5 s
            self.root.update_idletasks()
            self.identity.set_bios(bios, mcpx)
            self.root.configure(cursor='')
            self.fill_key()

    def live_key_file(self):
        path = self.browse('A file with the hard-drive key')
        if path:
            self.identity.key_from_file(path)
            self.fill_key()

    def live_drive(self):
        path = self.browse("A copy of your console's hard drive (raw image or .qcow2)")
        if path:
            self.identity.set_drive(path)

    def live_save(self):
        self.live_said(self.identity.save())

    def live_recover(self):
        """The gamertag and the 16-digit number, in their own small window; the number is masked and never kept."""
        tk = self.tk
        win = tk.Toplevel(self.root, bg='#05142e', padx=22, pady=18)
        win.title(self.t('Recover from Insignia'))
        win.transient(self.root)
        win.resizable(False, False)
        tag, number = tk.StringVar(), tk.StringVar()
        for row, (label, var, show) in enumerate(((self.t('Gamertag'), tag, ''),
                                                  (self.t('Recovery number (16 digits)'), number, '\u2022'))):
            tk.Label(win, text=label, bg='#05142e', fg=TEXT, font=self.font(14)).grid(row=row, column=0, sticky='w',
                                                                                     pady=6)
            e = tk.Entry(win, textvariable=var, show=show, width=26, bg='#041024', fg=TEXT, insertbackground=WHITE,
                         relief='flat', font=self.font(14))
            e.grid(row=row, column=1, padx=(14, 0), pady=6, ipady=4)
            if not row:
                e.focus_set()

        def go(event=None):
            digits = re.sub(r'\D', '', number.get())
            if not tag.get().strip() or len(digits) != 16:
                return
            number.set('')
            name = tag.get().strip()
            win.destroy()
            self.status = self.t('Recovering your account...')

            def work():
                result = self.identity.recover(name, digits)
                self.calls.put(lambda: (setattr(self, 'status', ''), self.draw(), self.live_said(result)))
            threading.Thread(target=work, daemon=True).start()
            self.draw()
        bar = tk.Frame(win, bg='#05142e')
        bar.grid(row=2, column=0, columnspan=2, sticky='e', pady=(12, 0))
        for label, command, bg in ((self.t('CANCEL'), win.destroy, PANEL), (self.t('RECOVER'), go, LIT)):
            tk.Button(bar, text=label, command=command, bg=bg, fg=WHITE, activebackground=LIT, activeforeground=WHITE,
                      relief='flat', padx=16, pady=6, font=self.font(13, True)).pack(side='left', padx=(10, 0))
        win.bind('<Return>', go)
        win.bind('<Escape>', lambda e: win.destroy())

    # ---- EXTRAS (native/config/extras.c) ----
    def refresh_extras(self):
        self.has_pack, self.has_vista = S.installed_pack(self.dest), S.installed_vista(self.dest)
        self.videos = []
        tool = S.BIN / 'halo2_videos'
        r = run_quiet([str(tool), 'list', str(self.dest)]) if tool.is_file() else None
        for line in (r.stdout.splitlines() if r and r.returncode == 0 else []):
            part = line.split('\t')
            if len(part) >= 3:
                self.videos.append(part)

    def draw_extras(self):
        W, H, y = self.w, self.h, 176
        busy = self.job.kind if self.job else ''
        x0, x1 = 44, W - 44
        self.section(x0, y, x1, 'Multiplayer Map Pack')
        if self.has_pack and busy != 'mappack':
            y = self.wrapped(x0 + 12, y + 18, x1 - x0 - 24, 40, self.t('Installed: the Multiplayer Map Pack\'s maps.'),
                             14, GOOD) + 26
        else:
            y = self.disc_form(x0, x1, y, 'mappack',
                               "The disc's nine maps and its bonus videos, from your own Halo 2 Multiplayer Map Pack "
                               "disc (an image, or a folder of its files).", self.pack_disc,
                               'Your Map Pack disc: its .iso, or a folder', 'INSTALL', self.browse_pack,
                               self.install_pack)
            y = self.videos_tick(x0, y, busy)
        self.section(x0, y, x1, 'Halo 2 Vista maps')
        if self.has_vista and busy != 'vista':
            y = self.wrapped(x0 + 12, y + 18, x1 - x0 - 24, 40, self.t('Installed: Uplift, District.'), 14, GOOD) + 26
        else:
            y = self.disc_form(x0, x1, y, 'vista',
                               'Uplift and District, the two maps only Halo 2 for Windows Vista had: built on this PC '
                               'from your Vista disc (an image, the drive, or a folder; about 140 MB).',
                               self.vista_disc, 'Your Halo 2 Vista disc: its .iso, the drive, or a folder', 'BUILD',
                               self.browse_vista, self.build_vista)
        self.section(x0, y, x1, 'Bonus videos')
        ready = [v for v in self.videos if v[2] != 'none']
        if not ready:
            if self.has_pack and busy != 'mappack':      # the maps are here, the videos were not wanted then
                self.disc_form(x0, x1, y, 'mappack', 'Not installed. They are on the Multiplayer Map Pack disc.',
                               self.pack_disc, 'Your Map Pack disc: its .iso, or a folder', 'INSTALL',
                               self.browse_pack, self.install_pack)
            else:
                self.wrapped(x0 + 12, y + 18, x1 - x0 - 24, 60,
                             self.t('Not installed. They are on the Multiplayer Map Pack disc.'), 14)
            return
        y += 20
        old = any(int(v[5]) for v in ready if len(v) > 5)      # beach has a copy a language
        if busy == 'encode':
            self.button(x1 - 118, y, x1, y + 34, 'STOP', self.stop_job)
            self.progress(x0 + 12, y + 3, x1 - 130, y + 31, self.job.permille, self.job.line or self.t('Working...'))
        else:
            note = self.job_note.get('encode')
            self.wrapped(x0 + 12, y + 4, x1 - x0 - 320, 30, self.t(note[0]) if note else
                         self.t('Click a video to play it. Space pauses, S shows subtitles, Esc closes.'), 13,
                         (GOOD if note[1] else BAD) if note else FINE)
            if old:
                self.button(x1 - 270, y, x1, y + 34, 'RE-ENCODE TO H.264', self.encode, False, not self.job)
        y += 44
        rows = max(1, int((H - 84 - y) // 34))
        cols = 1 + (len(ready) - 1) // rows
        cw = (x1 - x0) / cols
        for i, v in enumerate(ready):
            vx, vy, key = x0 + (i // rows) * cw, y + (i % rows) * 34, ('v', i)
            self.chamfer(vx, vy, vx + cw - 10, vy + 30, 6, LIT if self.hover == key else PANEL,
                         LIT_EDGE if self.hover == key else '#183a66')
            self.text(vx + 14, vy + 15, '\u25b6  ' + self.t(v[1]), 13, WHITE, width=cw - 100)
            length = '%d:%02d' % divmod(int(float(v[3])), 60) if len(v) > 3 and v[3] != '-' else ''
            self.text(vx + cw - 24, vy + 15, length + ('   H.264' if v[2] == 'mp4' else ''), 11, DIM, anchor='e')
            self.hit(vx, vy, vx + cw - 10, vy + 30, key, lambda v=v: self.play(v))

    def videos_tick(self, x0, y, busy):
        if busy != 'mappack':
            self.checkbox(x0 + 12, y - 8, 'Copy the bonus videos too (about 2.8 GB)', self.pack_videos, self.flip_videos)
            return y + 22
        return y

    def flip_videos(self):
        self.pack_videos = not self.pack_videos

    def disc_form(self, x0, x1, y, kind, text, disc, placeholder, label, browse, go):
        bottom = self.wrapped(x0 + 12, y + 18, x1 - x0 - 24, 40, self.t(text), 14)
        y = bottom + 8
        if self.job and self.job.kind == kind:
            self.button(x1 - 118, y, x1, y + 36, 'STOP', self.stop_job)
            self.progress(x0 + 12, y + 4, x1 - 130, y + 32, self.job.permille, self.job.line or self.t('Working...'))
        else:
            self.field(x0 + 12, y, x1 - 304, y + 36, disc, placeholder, browse)
            self.button(x1 - 294, y, x1 - 160, y + 36, 'BROWSE...', browse)
            self.button(x1 - 150, y, x1, y + 36, label, go, True, not self.job)
        note = self.job_note.get(kind)
        if note:
            bottom = self.wrapped(x0 + 12, y + 42, x1 - x0 - 24, 36, self.t(note[0]), 13, GOOD if note[1] else BAD)
            return bottom + 22
        return y + 62

    def draw_footer(self):
        W, H = self.w, self.h
        bx, by = W - 32, H - 60
        buttons = [('CANCEL', 110, self.close), ('SAVE', 110, self.save_and_close), ('RESET DEFAULTS', 170, self.reset)]
        if self.page == CONTROLS:       # no key on any action, to set each one: asks once more
            buttons.append((self.t('Press again to clear' if self.clear_armed else 'Clear All').upper(), 210, self.clear_keys))
        for label, width, action in buttons:
            self.button(bx - width, by, bx, by + 40, label, action, label == 'SAVE')
            bx -= width + 10
        room = bx - 46
        if self.listen:
            s, colour = 'Press a key, mouse button or the wheel. Esc cancels, Delete clears.', ORANGE
        elif self.status:
            s, colour = self.status, CYAN
        elif self.update and self.update[0] == 'AVAILABLE' and not self.job:
            self.chamfer(36, by, 36 + room, by + 40, 8, '#3a2206', ORANGE)
            self.text(50, by + 20, self.t('Version %s is available (you have %s).') % (self.update[1], S.VERSION), 14,
                      '#ffd696', width=room - 150)
            self.button(36 + room - 126, by + 5, 36 + room - 6, by + 35, 'UPDATE', self.install_update, True)
            return
        elif self.job and self.job.kind == 'update':
            self.progress(36, by + 5, 36 + room - 120, by + 35, self.job.permille, self.job.line)
            self.button(36 + room - 110, by + 2, 36 + room, by + 38, 'STOP', self.stop_job)
            return
        else:
            colour = '#96b2d2'
            s = {CONTROLS: 'Click a box, then press a key or mouse button. Right-click a box to clear it.',
                 EXTRAS: "Your discs' maps and bonus videos.",
                 LIVE: 'Keys and the recovery number are never shown or logged.'}.get(self.page)
            if not s:
                s = self.t('A running game takes changes saved here at once, the marked ones at its next start. Version %s.') % S.VERSION
        self.wrapped(36, by + 4, room, 34, self.t(s), 13, colour)

    # ---- actions ----
    def state(self):
        return dict(self.settings.values), [list(k) for k in self.keymap.keys]

    def set_page(self, page):
        self.page, self.help_row, self.sel, self.listen, self.status = page, -1, None, False, ''
        self.clear_armed = False
        if page == NETWORK:
            self.fw = None

    def step(self, row, d):
        self.settings.values[row[0]] = row[2][(self.choice(row) + d) % len(row[2])][0]
        self.help_row = ROWS[self.page].index(row) if self.page <= PAD else -1

    def pick_slot(self, action, slot):
        self.sel, self.listen, self.status = (action, slot), True, ''

    def bind_key(self, name):
        self.listen = False
        if not name:
            self.status = self.t('That key is kept for the game (Esc, F1, F9, Delete).')
            return
        action, slot = self.sel
        taken = self.keymap.bind(action, slot, name)
        shown = self.t(key_shown(name))
        if taken is not None and taken != action:
            self.status = self.t('%s moved here from %s.') % (shown, self.t(ACTIONS[taken][1]))
        else:
            self.status = self.t('%s is now %s.') % (shown, self.t(ACTIONS[action][1]))

    clear_armed = False

    def clear_keys(self):
        self.sel = None
        if self.clear_armed:
            self.keymap.clear_all()
            self.status = 'Every key is cleared. The arrows, Enter, Space and Backspace still work the menus.'
        else:
            self.status = 'Press Clear All again to take every key off every action.'
        self.clear_armed = not self.clear_armed

    def reset(self):
        """This page's defaults, as config.exe's: the keys on Controls, else every setting."""
        if self.page == CONTROLS:
            self.keymap.load_defaults()
            for row in ROWS[CONTROLS]:
                self.settings.values[row[0]] = row[3]
        else:
            keep = {r[0]: self.settings.values[r[0]] for r in ROWS[CONTROLS]}
            self.settings.defaults()
            self.settings.values.update(keep)
        self.sel, self.status = None, self.t('Defaults set. SAVE keeps them.')

    def save(self):
        try:
            self.settings.save()
            if self.keymap.keys != self.saved[1]:
                self.keymap.save()
        except OSError as e:
            self.status = self.t('The settings could not be saved: %s') % (e.strerror or e)
            return False
        self.saved = self.state()
        return True

    def save_and_close(self):
        if self.identity and self.identity.unsaved():   # this SAVE closes the window: keep the identity too
            result = self.identity.save()
            self.live_said(result)
            if not result:
                return
        if self.save():
            if self.job:
                self.status = self.t('Saved.')
            else:
                self.quit()

    def close(self):
        if self.job:
            from tkinter import messagebox
            if not messagebox.askyesno('Halo 2', self.t('Something is still being installed. Stop it and close?'),
                                       parent=self.root):
                return
            self.stop_job()
        self.quit()

    def run_job(self, kind, argv, done):
        if self.job:
            return
        self.job_note.pop(kind, None)
        self.status = ''

        def finished(job):
            self.job = None
            if job.stopping:
                self.job_note[kind] = ('Stopped.', False)
            else:
                self.job_note[kind] = done(job)
            self.refresh_extras()
        try:
            self.job = Job(kind, argv, finished)
        except OSError as e:
            self.job_note[kind] = (str(e), False)

    def stop_job(self):
        if self.job:
            self.job.stop()

    def add_voices(self, lang=0):
        """A voice pack from the player's own disc of another region (halo2_voices); lang: the language of a disc it
        does not know, chosen by the player."""
        if not lang:
            path = S.pick(self.root, self.t('Select your Halo 2 disc with the voices you want'), False, Path.home(),
                          filedialog())
            if not path:
                return
            self.voice_disc = path
        argv = [str(S.BIN / 'halo2_voices'), self.voice_disc, str(self.dest)] + (['--lang', LANG[lang]] if lang else [])
        before = set(S.voice_packs(self.dest))

        def done(j):
            if j.code == 7 and not lang:
                self.calls.put(self.ask_voice_language)
                return '', True
            if j.code:
                return j.error or 'The disc could not be read.', False
            new = [i for i in S.voice_packs(self.dest) if i not in before]
            if new or lang:
                self.settings.values['language'] = new[0] if new else lang
            return 'The voice pack is installed. SAVE to play in this language.', True
        self.run_job('voices', argv, done)

    def ask_voice_language(self):
        """The disc is not a known one: which language does it speak?"""
        import tkinter as tk
        m = tk.Menu(self.root, tearoff=0)
        m.add_command(label=self.t('This disc is not known yet. Which language does it speak?'), state='disabled')
        m.add_separator()
        for i in range(1, 8):
            m.add_command(label=LANG_NAMES[i], command=lambda i=i: self.add_voices(i))
        m.tk_popup(self.root.winfo_pointerx(), self.root.winfo_pointery())

    def textures(self):
        self.run_job('textures', setup_job('--textures-job', self.dest, '--parent', os.getpid()), lambda j: (
            'The hi-res texture pack is installed. The game uses it the next time it starts.' if j.code == 0 else
            j.error or 'The texture pack could not be installed.', j.code == 0))

    def install_update(self):
        def done(j):
            if j.code == 0:
                self.update = None
                self.status = self.t('Updated. The new version starts with the next start of the game.')
                return '', True
            self.status = j.error or self.t('The update could not be installed.')
            return self.status, False
        self.run_job('update', setup_job('--update-job', self.dest, '--parent', os.getpid()), done)

    def check_update(self):
        try:
            out = subprocess.run(setup_job('--update-check', self.dest), capture_output=True, text=True, timeout=40,
                                 env=dict(os.environ)).stdout.split()
        except (OSError, subprocess.SubprocessError):
            return
        if len(out) >= 2:
            self.update = out
            self.dirty = True

    def allow_firewall(self):
        rule = FW_RULE[self.fw[0]]
        if not shutil.which('pkexec'):
            self.job_note['firewall'] = ('Run this in a terminal: sudo sh -c "%s"' % rule, False)
            return

        def done(j):
            self.fw = None
            return ('System Link is allowed through the firewall.', True) if j.code == 0 else (
                'Not changed. In a terminal: sudo sh -c "%s"' % rule, False)
        self.run_job('firewall', ['pkexec', 'sh', '-c', rule], done)

    def browse_pack(self):
        path = S.pick(self.root, self.t('Select your Halo 2 Multiplayer Map Pack disc'), False, Path.home(),
                      filedialog())
        self.pack_disc = path or self.pack_disc

    def install_pack(self):
        if not self.pack_disc:
            self.browse_pack()
        if self.pack_disc:
            argv = [str(S.BIN / 'halo2_mappack'), self.pack_disc, str(self.dest / 'data')]
            if self.has_pack or self.pack_videos:
                lang = ('en', 'jp', 'de', 'fr', 'sp', 'it', 'ko', 'ch')[self.settings.values['language'] % 8]   # the disc's
                argv += ['--videos', str(self.dest / 'extras'), '--langs', 'en' if lang == 'en' else 'en,' + lang]
            if self.has_pack:
                argv.append('--no-maps')
            self.run_job('mappack', argv, lambda j: (
                'The Map Pack is installed. The game has its maps the next time it starts.' if j.code == 0 else
                'That is not the Halo 2 Multiplayer Map Pack disc.' if j.code in (3, 4) else
                j.error or 'The Map Pack could not be installed.', j.code == 0))

    def browse_vista(self):
        path = S.pick(self.root, self.t('Select your Halo 2 for Windows Vista disc'), False, Path.home(),
                      filedialog())
        self.vista_disc = path or self.vista_disc

    def build_vista(self):
        if not self.vista_disc:
            self.vista_disc = S.find_vista(self.dest) or ''     # beside the AppImage or in the install folder
        if not self.vista_disc:
            self.browse_vista()
        if self.vista_disc:
            self.run_job('vista', [str(S.BIN / 'halo2_vista'), self.vista_disc, str(self.dest / 'game_files' / 'maps'),
                                   str(self.dest / 'data')], lambda j: (
                'Uplift and District are installed. The game has them the next time it starts.' if j.code == 0 else
                'That is not the Halo 2 for Windows Vista disc.' if j.code in (2, 3) else
                j.error or 'Uplift and District could not be built.', j.code == 0))

    def play(self, video):
        argv = [str(S.BIN / 'halo2_videos'), 'play', str(self.dest), video[0], '--lang',
                LANG[self.settings.values['language'] % 8]]

        def work():
            try:
                r = subprocess.run(argv, capture_output=True, text=True, errors='replace', env=S.host_env())
                why = re.search(r'^ERROR (.*)', r.stdout, re.M)
                why = why.group(1) if why else ''
            except OSError as e:
                why = str(e)
            if why:
                self.calls.put(lambda: (setattr(self, 'status', why), self.draw()))
        threading.Thread(target=work, daemon=True).start()

    def encode(self):
        self.run_job('encode', [str(S.BIN / 'halo2_videos'), 'encode', str(self.dest), 'all'], lambda j: (
            'The videos are H.264 now.' if j.code == 0 else
            'No video encoder was found. Install ffmpeg to re-encode the videos; they also play as they are.'
            if j.code == 3 else j.error or 'The videos could not be re-encoded.', j.code == 0))

    def report(self):
        """config.c's Report a problem: the logs folder, and a new GitHub issue with the version and the PC."""
        logs = self.dest / 'data' / 'logs'
        newest = max(logs.glob('halo2-*.log'), key=lambda f: f.stat().st_mtime, default=None) if logs.is_dir() else None
        info = {}
        try:
            for line in Path('/etc/os-release').read_text().splitlines():
                k, _, v = line.partition('=')
                info[k] = v.strip('"')
        except OSError:
            pass
        cpu = re.search(r'model name\s*: (.*)', read_text('/proc/cpuinfo'))
        gpu = ''
        if newest:
            m = re.search(r'\[VK[^\]]*\].*?(?:device|GPU)[: ]+([^\n]+)', read_text(newest, 400000))
            gpu = m.group(1).strip()[:120] if m else ''
        body = ('**What happened?**\n\n\n**What did you expect?**\n\n\n**How to make it happen again:**\n\n\n---\n'
                'Halo 2 Recomp %s, Linux\n%s, kernel %s\nCPU: %s\nGPU: %s\n\nPlease drag the newest log onto this page: '
                '%s\n' % (S.VERSION, info.get('PRETTY_NAME', ''), os.uname().release, cpu.group(1) if cpu else '', gpu,
                          newest.name if newest else 'data/logs'))
        url = 'https://github.com/dalves408/halo2-recomp/issues/new?' + urllib.parse.urlencode(
            {'title': 'Problem: ', 'body': body}, quote_via=urllib.parse.quote)
        for target in ([str(logs)] if logs.is_dir() else []) + [url]:
            try:
                subprocess.Popen(['xdg-open', target], env=S.host_env(), stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, start_new_session=True)
            except OSError:
                self.status = self.t('Open this page in your browser: %s') % 'github.com/dalves408/halo2-recomp/issues'

    # ---- input ----
    def at(self, x, y):
        for h in reversed(self.hits):
            if h[0] <= x < h[2] and h[1] <= y < h[3]:
                return h
        return None

    def set_hover(self, key):
        if key != self.hover:
            self.hover = key
            if key and key[0] in 'r<>' and self.page <= PAD:
                self.help_row = key[1]
            self.draw()

    def on_motion(self, e):
        h = self.at(e.x, e.y)
        self.set_hover(h[4] if h else None)

    def on_button(self, e):
        if e.num in (4, 5, 6, 7):
            if self.listen and e.num < 6:
                self.bind_key('mwheelup' if e.num == 4 else 'mwheeldown')
                self.draw()
            return
        if self.listen:
            self.bind_key({1: 'mouse1', 2: 'mouse3', 3: 'mouse2', 8: 'mouse4', 9: 'mouse5'}.get(e.num))
        else:
            h = self.at(e.x, e.y)
            self.root.focus_set()
            if h and e.num == 3 and h[4][0] == 'k':
                self.keymap.clear(h[4][1], h[4][2])
            elif h and e.num == 1:
                if h[4][0] != 'k':
                    self.sel = None
                if h[5] != self.clear_keys:
                    self.clear_armed = False
                h[5]()
        if not self.closed:
            self.draw()

    def on_key(self, e):
        if self.key_entry and self.root.focus_get() == self.key_entry:
            return
        if self.listen:
            if e.keysym == 'Escape':
                self.listen = False
            elif e.keysym == 'Delete':
                self.listen = False
                self.keymap.clear(*self.sel)
            else:
                self.bind_key(key_name(e.keysym))
        elif e.keysym == 'Escape':
            self.close()
            if self.closed:
                return
        elif e.keysym in ('Tab', 'ISO_Left_Tab'):
            self.set_page((self.page + (-1 if e.keysym != 'Tab' or e.state & 1 else 1)) % len(TABS))
        else:
            return
        self.draw()

    dirty = closed = False

    def tick(self):
        while not self.calls.empty() and not self.closed:
            self.calls.get()()
        if self.closed:
            return
        if self.job and self.job.pump():
            self.dirty = True
        if self.dirty:
            self.dirty = False
            self.draw()
        self.root.after(120, self.tick)

    def quit(self):
        self.closed = True
        if self.identity:
            self.identity.cancel()          # a recovery still running
        self.root.destroy()


def status_colour(s):
    """config.c's status_color: done, still needed, or wrong."""
    if s.startswith(('OK', 'Saved', 'Verified', 'Account Recovery')):
        return '#78de96'
    if not s or s.startswith(('Needed', 'Optional', 'Not checked', 'Locked', 'Checking')):
        return '#96b2d2'
    return ORANGE


def read_text(path, limit=65536):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read(limit)
    except OSError:
        return ''


def filedialog():
    from tkinter import filedialog as fd
    return fd


def pick_file(root, title, kinds=None):
    """Any file, by the desktop's own picker when it has one."""
    start = str(Path.home())
    args = None
    if shutil.which('zenity'):
        args = ['zenity', '--file-selection', '--title=' + title, '--filename=' + start + '/']
    elif shutil.which('kdialog'):
        args = ['kdialog', '--title', title, '--getopenfilename', start]
    if args:
        try:
            r = subprocess.run(args, capture_output=True, text=True, env=S.host_env())
            if r.returncode in (0, 1):
                return r.stdout.strip()
        except OSError:
            pass
    return filedialog().askopenfilename(parent=root, title=title, initialdir=start) or ''


def main(dest):
    """--settings: the window for the game installed in dest. 2 when no window can be opened."""
    import tkinter as tk
    dest = Path(dest)
    if not S.installed_game(dest) and not (dest / 'game_files').is_dir():
        print('No installed game in %s.' % dest, file=sys.stderr)
        return 1
    try:
        if not S.display_answers():
            raise tk.TclError('no X display answers')
        root = tk.Tk(className='halo2-settings')
    except tk.TclError as e:
        print('Halo 2 Settings cannot open a window (%s).' % e, file=sys.stderr)
        return 2
    root.title('Halo 2 Settings')
    sw, sh = root.winfo_screenwidth(), root.winfo_screenheight()
    k = min(1.0, (sw - 40) / BASE_W, (sh - 90) / BASE_H)        # the Steam Deck's 1280 x 800 included
    if sh >= 1800:
        k = min((sw - 80) / BASE_W, (sh - 160) / BASE_H, 1.7)
    root.geometry('%dx%d' % (BASE_W * k, BASE_H * k))
    root.minsize(700, 540)
    icon = S.APPDIR / 'halo2-recomp.png'
    if icon.is_file():
        image = tk.PhotoImage(file=str(icon))
        root.iconphoto(True, image.subsample(max(1, image.width() // 128)))
    app = App(tk, root, dest)
    root.app = app
    page = os.environ.get('H2_SETTINGS_PAGE', '')
    if page.isdigit() and int(page) < len(TABS):
        app.set_page(int(page))
    root.mainloop()
    return 0
