"""gen_voices_manifest.py: writes installer/voices_manifest.h (halo2_voices.c) from discs' maps folders.

    python scripts/gen_voices_manifest.py <language index> <what> <maps folder> [...three per disc]

The English disc's rows come from installer/manifest.h. Language index: h2_lang.h (en ja de fr es it ko zh = 0..7)."""
import hashlib, os, re, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        while b := f.read(1 << 22):
            h.update(b)
    return h.digest()


def row(size, digest):
    return '{ %dULL, { %s } },' % (size, ','.join(map(str, digest)))


names = re.findall(r'"(\w+\.map)"', open(os.path.join(ROOT, 'src', 'h2_voices.c')).read())
ours = {}
for line in open(os.path.join(ROOT, 'installer', 'manifest.h')):
    m = re.match(r'\s*\{ "maps/([^"]+)", (\d+)ULL, \{([\d,]+)\}', line)
    if m:
        ours[m[1]] = (int(m[2]), bytes(map(int, m[3].split(','))))
a = sys.argv[1:]
discs = [(0, 'USA, Europe', None)] + [(int(a[i]), a[i + 1], a[i + 2]) for i in range(0, len(a) - 2, 3)]
out = ['/* voices_manifest.h: the campaign files of the discs whose voices are known (issue #14), and two files every',
       ' * Halo 2 disc of this version shares. Written by scripts/gen_voices_manifest.py from the discs. */',
       '#define VO_FILES %d' % len(names), 'static const char *const VO_NAME[VO_FILES] = {']
out += ['    "%s",' % n for n in names]
out += ['};', 'typedef struct { unsigned long long size; unsigned char sha256[32]; } VoFile;',
        '/* lang: h2_lang.h index; 0 = the English disc (nothing to add) */',
        'static const struct { int lang; const char *what; VoFile f[VO_FILES]; } VO_DISC[] = {']
for lang, what, src in discs:
    out.append('    { %d, "%s", {' % (lang, what))
    for n in names:
        out.append('        ' + (row(os.path.getsize(os.path.join(src, n)), sha(os.path.join(src, n))) if src else row(*ours[n])))
    out.append('    } },')
out += ['};', '/* the same on every disc of this version */',
        'static const char *const VO_SAME_NAME[2] = { "mainmenu.map", "shared.map" };', 'static const VoFile VO_SAME[2] = {']
out += ['    ' + row(*ours[n]) for n in ('mainmenu.map', 'shared.map')] + ['};', '']
open(os.path.join(ROOT, 'installer', 'voices_manifest.h'), 'w', newline='\n').write('\n'.join(out))
print('voices_manifest.h: %d discs, %d files each' % (len(discs), len(names)))
