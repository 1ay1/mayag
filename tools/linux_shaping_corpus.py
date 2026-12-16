#!/usr/bin/env python3
"""linux_shaping_corpus.py -- capture tests/data/shaping/expected_linux.txt.

The macOS corpus (corpus.txt / expected.txt) names Apple's system fonts, so
every line of it is skipped on Linux. This builds the Linux counterpart from
the Noto script fonts most distributions ship (/usr/share/fonts/noto): the
corpus' own texts for each script, plus seeded random sequences of that
script's characters (broken clusters, joiners, marks in every order), shaped
by HarfBuzz 15.1.0 -- the version mayag's shapers are ported from.

    HBS=~/.local/harfbuzz-15.1/bin/hb-shape tools/linux_shaping_corpus.py

HBS is any hb-shape 15.1 (tools/hb_shape_min.c is a stand-in that links
libharfbuzz 15.1). Cases where 15.1 itself is wrong (U+1026 stays
decomposed in Myanmar; fixed in 15.2) are left out. tools/font_fingerprints.py
-style fingerprints of the fonts go to tests/data/fonts.txt, so another build
of a font skips its cases instead of failing them.
"""
import os, random, subprocess, sys, unicodedata, collections

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
HBS = os.environ.get('HBS', 'hb-shape')
NOTO = os.environ.get('NOTO', '/usr/share/fonts/noto')
N = int(os.environ.get('N', '60'))          # random sequences per font

FONTS = {  # script -> (font file, block lo, hi)
    'DEVANAGARI': ('NotoSansDevanagari-Regular', 0x900, 0x97F), 'ARABIC': ('NotoSansArabic-Regular', 0x600, 0x6FF),
    'THAI': ('NotoSansThai-Regular', 0xE01, 0xE5B), 'BENGALI': ('NotoSansBengali-Regular', 0x980, 0x9FF),
    'TAMIL': ('NotoSansTamil-Regular', 0xB80, 0xBFF), 'TELUGU': ('NotoSansTelugu-Regular', 0xC00, 0xC7F),
    'HEBREW': ('NotoSansHebrew-Regular', 0x590, 0x5FF), 'KHMER': ('NotoSansKhmer-Regular', 0x1780, 0x17FF),
    'MYANMAR': ('NotoSansMyanmar-Regular', 0x1000, 0x109F), 'GUJARATI': ('NotoSansGujarati-Regular', 0xA80, 0xAFF),
    'KANNADA': ('NotoSansKannada-Regular', 0xC80, 0xCFF), 'MALAYALAM': ('NotoSansMalayalam-Regular', 0xD00, 0xD7F),
    'LAO': ('NotoSansLao-Regular', 0xE81, 0xEDF), 'SINHALA': ('NotoSansSinhala-Regular', 0xD80, 0xDFF),
    'ORIYA': ('NotoSansOriya-Regular', 0xB00, 0xB7F), 'GURMUKHI': ('NotoSansGurmukhi-Regular', 0xA00, 0xA7F),
    'GEORGIAN': ('NotoSansGeorgian-Regular', 0x10A0, 0x10FF), 'ARMENIAN': ('NotoSansArmenian-Regular', 0x531, 0x58F),
}

def script_of(text):
    c = collections.Counter()
    for ch in text:
        if ord(ch) < 0x250: continue
        try: c[unicodedata.name(ch).split()[0]] += 1
        except ValueError: pass
    return c.most_common(1)[0][0] if c else None

def shape(font, text):
    return subprocess.run([HBS, font, text], capture_output=True, text=True).stdout.strip()

def fingerprint(path):
    d = open(path, 'rb').read()
    n = len(d)
    data = d[:65536] + (d[n - 65536:] if n > 131072 else d[min(n, 65536):][:65536])
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return n, h

# Found by differential fuzzing, kept as named regressions: the dotted circle
# inserted into a broken syllable must not count as a letter, or the next
# syllable's left matra loses its 'init' form (U+09C7 U+09F0 U+09CB).
EXTRA = {'BENGALI': ['\u09C7\u09F0\u09CB', '\u09C7\u0995\u09CB', '\u0982\u09C7\u09F0\u09CB']}

random.seed(20260101)
texts = collections.defaultdict(list)
for line in open(os.path.join(ROOT, 'tests/data/shaping/corpus.txt'), encoding='utf-8').read().splitlines():
    p = line.split('|')
    if len(p) >= 2 and not line.startswith('#') and not p[2:3] == ['--variations=wght=700']:
        s = script_of(p[1])
        if s in FONTS: texts[s].append(p[1])
out, used = [], []
for script, (name, lo, hi) in FONTS.items():
    path = os.path.join(NOTO, name + '.ttf')
    if not os.path.exists(path): continue
    cps = [c for c in range(lo, hi + 1) if unicodedata.category(chr(c)) != 'Cn']
    cases = list(dict.fromkeys(texts[script] + EXTRA.get(script, [])))
    for _ in range(N):
        cases.append(''.join(chr(random.choice(cps) if random.random() < .9 else random.choice([0x200D, 0x200C, 0x20, 0x31, 0x2E]))
                             for _ in range(random.randint(2, 10))))
    for t in cases:
        if script == 'MYANMAR' and '\u1026' in t: continue   # 15.1 leaves it decomposed; fixed in 15.2
        if script == 'SINHALA' and ' ' in t: continue          # 15.2 changed space + dependent vowel (USE)
        out.append('%s|%s||%s' % (path, t, shape(path, t)))
    used.append(path)
open(os.path.join(ROOT, 'tests/data/shaping/expected_linux.txt'), 'w', encoding='utf-8').write('\n'.join(out) + '\n')
mf = os.path.join(ROOT, 'tests/data/fonts.txt')
lines = open(mf).read().splitlines()
known = {l.rsplit(' ', 2)[0]: i for i, l in enumerate(lines) if l and not l.startswith('#')}
for p in used:
    n, h = fingerprint(p)
    entry = '%s %d %016x' % (p, n, h)
    if p in known: lines[known[p]] = entry
    else: lines.append(entry)
open(mf, 'w').write('\n'.join(lines) + '\n')
print('wrote %d cases over %d fonts' % (len(out), len(used)))
