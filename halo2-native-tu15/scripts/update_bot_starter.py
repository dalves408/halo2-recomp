#!/usr/bin/env python3
"""Refreshes installer/bot_starter, the bots' starter memory every release ships. Run before each release.

    python scripts/update_bot_starter.py [--hub http://ADDRESS:3091] [FOLDER ...]

FOLDER: a data/bot_memory folder of a machine whose bots have been playing. --hub: also every copy on the bot hub
(tools/bot-hub). For each of the game's own maps the copy with the most experience is taken (the machines merge each
other's as they play, so that one holds the others' too). Kept out, always: names (players' and bots'), the records
against players and the skill level (_rivals, _challenge, _bots), and anything that isn't a line this script knows.
Lifts (<map>_lifts.txt) go in when they were ridden twice, by any machine.
The game merges a changed starter into what a player's bots already learned (src/h2_bot.c mem_starter).
"""
import argparse, json, re, sys, urllib.request
from pathlib import Path

OUT = Path(__file__).resolve().parent.parent / 'installer' / 'bot_starter'
MAPS = '''ascension backwash beavercreek burial_mounds coagulation colossus containment cyclotron deltatap derelict dune
elongation foundation gemini headlong highplains2 lockout midship needle street_sweeper triplicate turf warlock waterworks
zanzibar 01b_spacestation 03a_oldmombasa 03b_newmombasa 04a_gasgiant'''.split()
N, H, W = r' -?\d+(?:\.\d+)?', r' [0-9A-Fa-f]{1,8}', r' [a-z_]+'
LINES = {   # every line a map file may have in the starter; no free text among them
    'runs': N, 'minutes': N, 'deaths': N, 'falls': N, 'stucks': N, 'push': N, 'cover': N,
    'spot': W + N * 3 + f'(?:{N}){{1,2}}', 'node': N * 3, 'edge': N * 3, 'prog': N * 7,
    'vside': H + N * 9, 'vvalue': H + N * 2, 'vdrove': H, 'vseat': H + N * 2, 'vtold': H * 2,
    'wspd30': H + N * 2, 'wmi30': H + N * 9, 'wrec': W + N * 2, 'wspot': W + N * 5, 'team': N * 4, 'obl': W + N * 6,
}
LINES = {k: re.compile(k + v) for k, v in LINES.items()}
MELEE = re.compile('melee' + H * 2 + N * 26)
LIFT = re.compile('lift' + N * 6)


def clean(text, name):
    """the lines to ship, and how much experience they hold"""
    out, score = [], 0.0
    for line in text.splitlines():
        line = line.strip()
        kind = line.split(' ', 1)[0]
        if name == '_fight':
            if MELEE.fullmatch(line):
                out.append(line); score += sum(map(int, line.split()[3::2]))
        elif kind in LINES and LINES[kind].fullmatch(line):
            f = line.split()
            out.append(line)
            if kind == 'wrec': score += float(f[2]) + float(f[3])
            elif kind == 'spot': score += int(f[5]) * 0.1
            elif kind == 'prog': score += int(f[5])
            elif kind == 'obl': score += sum(map(int, f[2:]))
            elif kind == 'edge': score += 0.1
    return out, score


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('folders', nargs='*', type=Path)
    a.add_argument('--hub')
    a.add_argument('--out', type=Path, default=OUT)
    a = a.parse_args()
    if not a.folders and not a.hub: sys.exit('give a bot_memory folder, --hub, or both')
    copies = {}
    for d in a.folders:
        if not d.is_dir(): sys.exit(f'no such folder: {d}')
        for p in d.glob('*.txt'): copies.setdefault(p.stem, []).append((d.name, p.read_text(errors='replace')))
    if a.hub:
        get = lambda path: urllib.request.urlopen(a.hub.rstrip('/') + path, timeout=30).read().decode('utf-8', 'replace')
        for name, sources in json.loads(get('/api/state'))['files'].items():
            if name in MAPS or name == '_fight':
                for s in sources: copies.setdefault(name, []).append((s, get(f'/files/{name}/{s}.txt')))
    a.out.mkdir(parents=True, exist_ok=True)
    for name in ['_fight'] + MAPS:
        old = a.out / (name + '.txt')
        best = max((clean(t, name) + (s,) for s, t in copies.get(name, [])), key=lambda c: c[1], default=([], 0, ''))
        before = clean(old.read_text(), name) if old.exists() else ([], 0)
        if best[1] <= before[1]:
            if old.exists(): old.write_text(head(name) + '\n'.join(before[0]) + '\n', newline='\n')
            print(f'{name:18} kept: {before[1]:.0f}, nothing newer has more')
            continue
        old.write_text(head(name) + '\n'.join(best[0]) + '\n', newline='\n')
        print(f'{name:18} {before[1]:8.0f} -> {best[1]:8.0f}  from {best[2]}, {len(best[0])} lines')
    for name in MAPS:
        rides = [tuple(map(float, l.split()[1:])) for _, t in copies.get(name + '_lifts', []) for l in t.splitlines() if LIFT.fullmatch(l.strip())]
        far = lambda p, q: sum((x - y) ** 2 for x, y in zip(p, q)) ** 0.5
        keep = []
        for r in rides:
            same = sum(far(r[:3], q[:3]) < 1.5 and far(r[3:], q[3:]) < 2.5 for q in rides)
            if same >= 2 and not any(far(r[:3], q[:3]) < 1.5 and far(r[3:], q[3:]) < 2.5 for q in keep): keep.append(r)
        if keep:
            (a.out / (name + '_lifts.txt')).write_text(''.join('lift ' + ' '.join('%.2f' % v for v in r) + '\n' for r in keep), newline='\n')
            print(f'{name:18} {len(keep)} lift(s)')


def head(name):
    return '# Halo 2 bots\' starter memory' + ('' if name == '_fight' else ' for ' + name) + '\n'


if __name__ == '__main__':
    main()
