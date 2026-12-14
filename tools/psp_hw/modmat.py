#!/usr/bin/env python3
"""Print the materials, combiner stages and textures of a Pikmin .mod file."""
import struct, sys

CC = ['CPREV','APREV','C0','A0','C1','A1','C2','A2','TEXC','TEXA','RASC','RASA','ONE','HALF','KONST','0']
CA = ['APREV','A0','A1','A2','TEXA','RASA','KONST','0']
FMT = ['RGB565','CMPR','RGB5A3','I4','I8','IA4','IA8','RGBA8']
BLEND = ['0','1','SC','1-SC','SA','1-SA','DA','1-DA']
SRC = ['POS','NRM','BINRM','TAN'] + ['TEX%d' % i for i in range(8)]


class Reader:
    def __init__(self, data, pos=0): self.d, self.p = data, pos
    def get(self, fmt):
        v = struct.unpack_from('>' + fmt, self.d, self.p); self.p += struct.calcsize('>' + fmt)
        return v[0] if len(v) == 1 else v
    def align(self): self.p = (self.p + 31) & ~31
    def anim(self, channels, key):
        for _ in range(self.get('I')): self.p += 4 + channels * key


def combiner(a, names, alpha=False):
    regs = ['PREV', 'REG0', 'REG1', 'REG2']
    s = 'lerp(%s,%s,%s)%s%s' % (*[names[x] if x < len(names) else x for x in a[:3]], '-' if a[4] == 1 else '+', names[a[3]] if a[3] < len(names) else a[3])
    return s + ['', '+.5', '-.5', '?'][a[5]] + ['', 'x2', 'x4', '/2'][a[6]] + ('' if a[7] else ' noclamp') + ' -> ' + regs[a[8]]


def dump(path):
    data = open(path, 'rb').read(); r = Reader(data); attributes = []
    print('==', path)
    chunks = {}
    while r.p + 8 <= len(data):
        kind, size = r.get('II'); chunks.setdefault(kind, (r.p, size)); r.p += size
        if kind == 0xffff: break
    if 0x20 in chunks:
        r.p = chunks[0x20][0]; count = r.get('I'); r.align()
        for i in range(count):
            w, h, f, mips = r.get('HHII'); r.p += 16; n = r.get('I'); r.p += n
            print('image %d: %dx%d %s mips=%d' % (i, w, h, FMT[f] if f < 8 else f, mips))
    if 0x22 in chunks:
        r.p = chunks[0x22][0]; count = r.get('I'); r.align()
        for i in range(count):
            image, _, tiling, mips, bias = r.get('hhHHf'); attributes.append(image)
            wrap = ['repeat', 'clamp', 'mirror', 'both']
            print('texture %d: image %d wrap %s/%s bias %.2f' % (i, image, wrap[tiling & 3], wrap[tiling >> 8 & 3], bias))
    if 0x30 not in chunks: return
    r.p = chunks[0x30][0]; materials, tevs = r.get('II'); r.align()
    for i in range(tevs):
        print('tev %d:' % i)
        for reg in range(3):
            colour = r.get('4h'); frames, speed = r.get('If'); r.anim(3, 12); r.anim(1, 12)
            print('  REG%d %s%s' % (reg, colour, ' animated %d' % frames if frames else ''))
        print('  KONST', [r.get('4B') for _ in range(4)])
        for s in range(r.get('I')):
            v = r.get('32B')
            print('  stage %d: coord %d map %d chan %d ksel %d/%d' % (s, *v[1:6]))
            print('    colour', combiner(v[8:20], CC)); print('    alpha ', combiner(v[20:32], CA))
    for i in range(materials):
        flags, texture = r.get('Ii'); colour = r.get('4B')
        print('material %d: flags %x texture %d colour %s' % (i, flags, texture, colour), end='')
        if not flags & 1: print(); continue
        tev = r.get('i'); colour = r.get('4B'); frames, speed = r.get('If'); r.anim(3, 12); r.anim(1, 12)
        light, _ = r.get('If'); pe = r.get('4I')
        print(' tev %d colour %s%s light %x' % (tev, colour, ' animated %d' % frames if frames else '', light))
        b = pe[3]; print('    pe %d blend %d %s*src + %s*dst alphacmp %x ztest %x' % (pe[0], b & 15, BLEND[b >> 4 & 7], BLEND[b >> 8 & 7], pe[1], pe[2]))
        scale = r.get('I'); r.p += 12
        for g in range(r.get('I')):
            coord, kind, source, matrix = r.get('4B')
            print('    texgen coord %d type %d src %s matrix %d' % (coord, kind, SRC[source] if source < 12 else source, matrix))
        for t in range(r.get('I')):
            attr, _, _, *u = r.get('IHH4B'); factor, frames, speed = r.get('IIf'); srt = r.get('7f')
            r.anim(3, 12); r.anim(3, 12); r.anim(3, 12)
            print('    map %d: texture %d u11=%d factor %x frames %d srt %s' % (t, attr, u[1], factor, frames, [round(x, 3) for x in srt]))


for path in sys.argv[1:]: dump(path)
