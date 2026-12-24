"""gen_regions.py: writes installer/regions.h, the Halo 2 discs of other regions the importer takes (issue #63).

    python -I scripts/gen_regions.py list <disc image> <out folder>          the disc's files.txt and its two programs
    python -I scripts/gen_regions.py write <USA files> <lang> <code> <name> <out folder> [...four per disc]

<USA files>: a folder with the USA/Europe disc's default.xbe and downloader.xbe. lang: h2_lang.h's index.
The regional programs hold the same code and data as the USA/Europe disc's; only their headers (date, region, signature)
differ, so regions.h has the difference of those bytes, not the bytes: it makes nothing without the player's disc."""
import hashlib, os, re, struct, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
XBES = ('default.xbe', 'downloader.xbe')


def make_list(iso, out):
    os.makedirs(out, exist_ok=True)
    f = open(iso, 'rb')
    for base in (0, 0x18300000, 0xFD90000, 0x2080000):
        f.seek(base + 0x10000)
        if f.read(20) == b'MICROSOFT*XBOX*MEDIA':
            break
    else:
        sys.exit('not an Xbox disc image')
    root = struct.unpack('<II', f.read(8))
    files = []

    def walk(sector, size, prefix):
        f.seek(base + sector * 2048)
        d, todo, seen = f.read(size), [0], set()
        while todo:
            o = todo.pop()
            if o in seen or o + 14 > len(d):
                continue
            seen.add(o)
            left, right, sec, sz, attr, n = struct.unpack_from('<HHIIBB', d, o)
            if left == 0xFFFF:
                continue
            name = prefix + d[o + 14:o + 14 + n].decode('latin1')
            todo += [v * 4 for v in (left, right) if v]
            walk(sec, sz, name + '/') if attr & 16 else files.append((name, sec, sz))
    walk(*root, '')
    with open(os.path.join(out, 'files.txt'), 'w') as rows:
        for name, sec, sz in sorted(files):
            h, left = hashlib.sha256(), sz
            f.seek(base + sec * 2048)
            keep = open(os.path.join(out, name), 'wb') if name.lower() in XBES else None
            while left:
                b = f.read(min(left, 1 << 22))
                if not b:
                    sys.exit(name + ' is cut short')
                h.update(b)
                left -= len(b)
                if keep:
                    keep.write(b)
            print(name, sz, h.hexdigest(), file=rows)


def write(usa, discs):
    ours = {}
    for line in open(os.path.join(ROOT, 'installer', 'manifest.h')):
        m = re.match(r'\s*\{ "([^"]+)", (\d+)ULL, \{([\d,]+)\}, (\d)', line)
        if m and m[4] == '0':
            ours[m[1]] = (int(m[2]), bytes(map(int, m[3].split(','))).hex())
    rows, deltas, names = [], [], []
    for lang, code, what, folder in discs:
        theirs = {}
        for line in open(os.path.join(folder, 'files.txt')):
            name, size, sha = line.rsplit(' ', 2)
            theirs[name.lower()] = (int(size), sha.strip())
        for p in ours:
            if p.lower() not in theirs:
                sys.exit('%s: %s is missing' % (what, p))
        for p in [x for x in ours if theirs[x.lower()] != ours[x]] + list(XBES):
            size, sha = theirs[p.lower()]
            rows.append('    { "%s", %dULL, {%s}, %s },' % (p, size, ','.join(str(b) for b in bytes.fromhex(sha)), lang))
        for k, x in enumerate(XBES):
            a, b = (open(os.path.join(d, x), 'rb').read() for d in (folder, usa))
            if len(a) != len(b):
                sys.exit(x + ': another size')
            at = [i for i in range(len(a)) if a[i] != b[i]]
            if at[-1] >= 0x1000:
                sys.exit(x + ': more than the header differs')
            lo, hi = at[0], at[-1] + 1
            deltas.append('    { %s, %d, %d, %d, {%s} },' % (lang, k, lo, hi - lo,
                          ','.join(str((b[i] - a[i]) & 255) for i in range(lo, hi))))
        names.append('    { %s, "%s", "%s" },' % (lang, code, what))
    most = max(int(d.split(',')[3]) for d in deltas)
    out = ['/* regions.h: the Halo 2 discs of other regions the importer takes besides the USA/Europe one (issue #63).',
           ' * Written by scripts/gen_regions.py from the discs: sizes, SHA-256 and byte differences only, no game data. */',
           '/* lang: h2_lang.h index, the language of the disc\'s campaign voices */',
           '#define REGION_COUNT %d' % len(names),
           'static const struct { int lang; const char *code, *name; } REGIONS[REGION_COUNT] = {', *names, '};',
           '/* the files that differ from manifest.h\'s, and the disc\'s own (retail) programs; the last number is the region\'s lang */',
           'static const struct { const char *path; unsigned long long size; unsigned char sha256[32]; int lang; } REGION_FILES[] = {',
           *rows, '};',
           '/* added byte by byte (from `at` on) to a regional program (0 default.xbe, 1 downloader.xbe): the USA/Europe one */',
           'static const struct { int lang, file, at, n; unsigned char add[%d]; } REGION_DELTA[] = {' % most, *deltas, '};', '']
    open(os.path.join(ROOT, 'installer', 'regions.h'), 'w', newline='\n').write('\n'.join(out))
    print('regions.h: %d discs, %d files' % (len(names), len(rows)))


a = sys.argv[1:]
if len(a) == 3 and a[0] == 'list':
    make_list(a[1], a[2])
elif len(a) >= 6 and a[0] == 'write':
    write(a[1], [a[i:i + 4] for i in range(2, len(a) - 3, 4)])
else:
    sys.exit(__doc__)
