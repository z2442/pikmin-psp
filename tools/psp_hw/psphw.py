#!/usr/bin/env python3
"""Drive the PSP dev build over PSPLink: load, press buttons, screenshot, profile.

Needs usbhostfs_pc running from the repository root, PSPLink on the PSP, and
`make -f Makefile.psp psp-game-dev`. Runs from build/psp/hwtest so saves and
logs in the normal build directory are never touched.

  psphw.py run [elf-dir]          reset nothing, install and start the dev build
  psphw.py stop                   reset PSPLink (ends the running game)
  psphw.py press cross start ...  tap buttons in order (name:ms sets hold time)
  psphw.py hold up cross          hold buttons/stick until the next command
  psphw.py stick X Y              hold analog stick (-127..127, +Y is up)
  psphw.py release
  psphw.py shot out.png
  psphw.py prof [seconds]         true PC sampling profile (~2 kHz)
  psphw.py flags N                measurement switches (gPspRemoteFlags in PspGxBackend.cpp)
  psphw.py perf [n]               last n performance.log windows
"""
import bisect, os, re, struct, subprocess, sys, time, zlib, shutil
from collections import Counter, defaultdict

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
REL = 'build/psp/hwtest'
DIR = os.path.join(ROOT, REL)
ELF = os.path.join(DIR, 'pikmin-psp.elf')
BUTTONS = dict(select=1, start=8, up=0x10, right=0x20, down=0x40, left=0x80, l=0x100, r=0x200,
               triangle=0x1000, circle=0x2000, cross=0x4000, square=0x8000)


def sh(cmd, timeout=20):
    try:
        return subprocess.run(['pspsh', '-e', cmd], capture_output=True, text=True, timeout=timeout, errors='replace').stdout
    except subprocess.TimeoutExpired:
        return ''


def module():
    m = re.search(r'UID: (0x[0-9A-F]+).*"Pikmin PSP Game"', sh('modlist'))
    if not m: sys.exit('game is not running')
    return m.group(1)


def base():
    return int(re.search(r'TextAddr: (0x[0-9A-F]+)', sh('modinfo ' + module())).group(1), 16)


def symbol(name):
    for line in subprocess.run(['psp-nm', ELF], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if p[-1] == name: return int(p[0], 16)
    sys.exit('no symbol ' + name)


_pad = None
def pad(buttons, x=0, y=0, enable=1):
    global _pad
    if _pad is None: _pad = base() + symbol('gPspRemotePad')
    stick = (max(0, min(255, 128 + x))) | (max(0, min(255, 127 - y)) << 8)
    sh('pokew 0x%x 0x%x 0x%x 0x%x' % (_pad, enable, buttons, stick))


def run(build='build/psp/GPIE01_01-game-dev'):
    os.makedirs(DIR, exist_ok=True)
    for f in ('pikmin-psp.prx', 'pikmin-psp.elf'):
        shutil.copy(os.path.join(ROOT, build, f), DIR)
    if not os.path.exists(DIR + '/data'): os.symlink('../GPIE01_01-game/data', DIR + '/data')
    print(sh('ldstart host0:/%s/pikmin-psp.prx' % REL, 60).strip())


def shot(out):
    tmp = DIR + '/shot.bmp'
    if os.path.exists(tmp): os.remove(tmp)
    sh('scrshot host0:/%s/shot.bmp' % REL)
    for _ in range(20):
        if os.path.exists(tmp) and os.path.getsize(tmp) > 390000: break
        time.sleep(.1)
    d = open(tmp, 'rb').read()
    off, = struct.unpack_from('<I', d, 10); w, h = struct.unpack_from('<ii', d, 18); bpp, = struct.unpack_from('<H', d, 28)
    b = bpp // 8; stride = (w * b + 3) & ~3; rows = []
    for y in range(abs(h)):
        r = d[off + y * stride:off + y * stride + w * b]; o = bytearray(w * 3)
        o[0::3] = r[2::b]; o[1::3] = r[1::b]; o[2::3] = r[0::b]; rows.append(b'\0' + bytes(o))
    if h > 0: rows.reverse()
    chunk = lambda t, x: struct.pack('>I', len(x)) + t + x + struct.pack('>I', zlib.crc32(t + x))
    open(out, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, abs(h), 8, 2, 0, 0, 0))
                          + chunk(b'IDAT', zlib.compress(b''.join(rows))) + chunk(b'IEND', b''))


def prof(seconds=10, top=45):
    here = os.path.dirname(os.path.abspath(__file__))
    if not os.path.exists(DIR + '/pcsampler.prx'):
        subprocess.run(['make', '-C', here + '/pcsampler'], check=True, stdout=subprocess.DEVNULL)
        shutil.copy(here + '/pcsampler/pcsampler.prx', DIR)
    out = DIR + '/pcs.bin'
    if os.path.exists(out): os.remove(out)
    text = base()
    sh('ldstart host0:/%s/pcsampler.prx %d' % (REL, seconds))
    time.sleep(seconds + .5)
    for _ in range(50):
        if os.path.exists(out) and os.path.getsize(out): break
        time.sleep(.1)
    time.sleep(.5)
    syms = []
    for l in subprocess.run(['psp-nm', '-C', '-n', '--defined-only', ELF], capture_output=True, text=True).stdout.splitlines():
        p = l.split(None, 2)
        if len(p) == 3 and p[1].lower() in 'tw': syms.append((int(p[0], 16), p[2]))
    addrs = [s[0] for s in syms]; d = open(out, 'rb').read(); pcs = struct.unpack('<%dI' % (len(d) // 4), d)
    c = Counter(); lines = defaultdict(Counter); kernel = Counter()
    for x in pcs:
        if x >= 0x80000000: n = '[kernel]'; kernel[x] += 1
        elif text <= x < text + addrs[-1] + 4096:
            n = syms[bisect.bisect_right(addrs, x - text) - 1][1]; lines[n][x - text] += 1
        else: n = '[other user module]'
        c[n] += 1
    print('%d samples over %ds; text base %#x' % (len(pcs), seconds, text))
    for n, v in c.most_common(top): print('%5.1f%% %6d %s' % (100 * v / len(pcs), v, n[:120]))
    print('kernel pcs (the single hottest is normally the idle loop):', [(hex(k), v) for k, v in kernel.most_common(6)])
    want = os.environ.get('HOT')
    if want:
        for n in lines:
            if want in n: print(n, [(hex(k), v) for k, v in lines[n].most_common(30)])


def perf(n=1):
    blocks = re.split(r'(?m)^(?=frame=)', open(DIR + '/performance.log').read())[1:]
    for b in blocks[-n:]:
        v = dict(re.findall(r'(\w+)=([\d.]+)', b))
        print(' '.join('%s=%s' % (k, v.get(k)) for k in ('frame', 'fps', 'frame_ms', 'main_cpu_ms', 'audio_cpu_ms', 'render_ms', 'mesh_ms',
              'texture_ms', 'present_wait_ms', 'list_wait_ms', 'copy_ms', 'pacing_ms', 'draws', 'submitted_indices', 'texture_misses', 'decoded_vertices')))


def main():
    a = sys.argv[1:]
    if not a: sys.exit(__doc__)
    c, a = a[0], a[1:]
    if c == 'run': run(*a)
    elif c == 'stop': print(sh('reset').strip())
    elif c == 'press':
        for n in a:
            n, _, ms = n.partition(':')
            if n.startswith('wait'): time.sleep(float(ms) / 1000); continue
            pad(BUTTONS[n]); time.sleep(float(ms or 150) / 1000); pad(0); time.sleep(.15)
    elif c == 'hold': pad(sum(BUTTONS[n] for n in a))
    elif c == 'stick': pad(sum(BUTTONS[n] for n in a[2:]), int(a[0]), int(a[1]))
    elif c == 'release': pad(0, enable=0)
    elif c == 'shot': shot(a[0])
    elif c == 'prof': prof(int(a[0]) if a else 10)
    elif c == 'flags': sh('pokew 0x%x %s' % (base() + symbol('gPspRemoteFlags'), a[0]))
    elif c == 'perf': perf(int(a[0]) if a else 1)
    else: sys.exit(__doc__)


if __name__ == '__main__': main()
