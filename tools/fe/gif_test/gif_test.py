#!/usr/bin/env python3
"""Test of fe_gif.cpp: GIFs made with Pillow are decoded by the C++ decoder (gif_dump) and compared
with what Pillow shows. Needs g++ and Pillow. Usage: python3 tools/fe/gif_test/gif_test.py"""
import os, random, subprocess, sys, tempfile
from PIL import Image, ImageDraw, ImageSequence

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
tmp = tempfile.mkdtemp(prefix='fegif')
exe = os.path.join(tmp, 'gif_dump')
subprocess.check_call(['g++', '-O1', '-std=gnu++14', '-o', exe, os.path.join(HERE, 'gif_dump.cpp'), os.path.join(ROOT, 'fe_gif.cpp')])

fails = 0
def check(name, ok, info=''):
    global fails
    print(('ok    ' if ok else 'FAIL  ') + name + (('  ' + info) if info and not ok else ''))
    fails += not ok

def decode(path):
    out = subprocess.run([exe, path], capture_output=True).stdout
    nl = out.index(b'\n')
    w, h, n = map(int, out[:nl].split())
    pos = nl + 1
    frames, delays = [], []
    for _ in range(n):
        nl = out.index(b'\n', pos)
        delays.append(int(out[pos:nl]))
        pos = nl + 1
        frames.append(Image.frombytes('RGBA', (w, h), out[pos:pos + w * h * 4]))
        pos += w * h * 4 + 1
    return w, h, frames, delays

def same(a, b):
    """RGBA images: same alpha everywhere, same color where it is opaque"""
    pa, pb = a.load(), b.load()
    for y in range(a.height):
        for x in range(a.width):
            p, q = pa[x, y], pb[x, y]
            if (p[3] > 0) != (q[3] > 0) or (p[3] > 0 and p[:3] != q[:3]):
                return False
    return True

def compare(name, path, delays=None):
    w, h, frames, got = decode(path)
    ref = Image.open(path)
    want = [f.convert('RGBA') for f in ImageSequence.Iterator(ref)]
    if len(want) != len(frames):
        return check(name, False, 'frames %d != %d' % (len(frames), len(want)))
    for i, (a, b) in enumerate(zip(frames, want)):
        if not same(a, b):
            return check(name, False, 'frame %d differs' % i)
    if delays and got != delays:
        return check(name, False, 'delays %s != %s' % (got, delays))
    check(name, True)

def make_frames(n, w, h, seed, alpha=False):
    rnd = random.Random(seed)
    frames = []
    for i in range(n):
        im = Image.new('RGBA', (w, h), (0, 0, 0, 0) if alpha else (20, 30, 40, 255))
        d = ImageDraw.Draw(im)
        for _ in range(4):
            x, y = rnd.randrange(w), rnd.randrange(h)
            d.ellipse([x, y, x + rnd.randrange(3, w // 2), y + rnd.randrange(3, h // 2)], fill=(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256), 255))
        frames.append(im)
    return frames

# opaque, interlaced (Pillow's default) and not
fr = make_frames(5, 37, 29, 1)
for inter in (True, False):
    p = os.path.join(tmp, 'a%d.gif' % inter)
    fr[0].save(p, save_all=True, append_images=fr[1:], duration=[40, 70, 100, 130, 500], loop=0, interlace=inter, disposal=1)
    compare('opaque, interlace=%s, delays' % inter, p, [40, 70, 100, 130, 500])

# transparency with each disposal method
for disp in (0, 1, 2, 3):
    fr = make_frames(6, 41, 33, 10 + disp, alpha=True)
    p = os.path.join(tmp, 'd%d.gif' % disp)
    fr[0].save(p, save_all=True, append_images=fr[1:], duration=50, loop=0, disposal=disp, transparency=0)
    compare('transparent, disposal %d' % disp, p)

# many colors (more than 128: 8 bit codes), long LZW (the table fills up and starts again)
rnd = random.Random(7)
big = Image.new('RGB', (160, 120))
big.putdata([(rnd.randrange(256), rnd.randrange(256), rnd.randrange(256)) for _ in range(160 * 120)])
big2 = big.transpose(Image.FLIP_LEFT_RIGHT)
p = os.path.join(tmp, 'big.gif')
big.save(p, save_all=True, append_images=[big2], duration=100, loop=0)
compare('noise 160x120: the LZW table fills up', p)

# a pattern with few colors and runs (KwKwK codes)
im = Image.new('P', (64, 64))
im.putpalette([0, 0, 0, 255, 255, 255] + [0] * 762)
im.putdata([(x // 3 + y) % 2 for y in range(64) for x in range(64)])
p = os.path.join(tmp, 'runs.gif')
im.save(p)
compare('runs of a few colors', p)

# small min code size (2 colors)
p = os.path.join(tmp, 'two.gif')
im2 = Image.new('1', (50, 50))
im2.putdata([(x * y) % 3 == 0 for y in range(50) for x in range(50)])
im2.save(p)
compare('two colors', p)

# a GIF made by ffmpeg (several frames, optimized)
p = os.path.join(tmp, 'ff.gif')
if subprocess.call(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc=size=96x64:rate=10:duration=1', p]) == 0:
    compare('ffmpeg testsrc (frames of a part of the picture)', p)

# not a GIF, truncated
junk = os.path.join(tmp, 'junk.gif')
open(junk, 'wb').write(b'not a gif at all, but long enough to be read')
check('not a GIF: 0 frames', subprocess.run([exe, junk], capture_output=True).stdout.split()[2] == b'0')
data = open(os.path.join(tmp, 'a0.gif'), 'rb').read()
cut = os.path.join(tmp, 'cut.gif')
open(cut, 'wb').write(data[:len(data) // 2])
w, h, frames, _ = decode(cut)
check('truncated file: the frames before the cut', 0 < len(frames) < 5)
for k in range(30):
    rnd = random.Random(k)
    bad = bytearray(data)
    for _ in range(8):
        bad[rnd.randrange(len(bad))] = rnd.randrange(256)
    open(cut, 'wb').write(bytes(bad))
    r = subprocess.run([exe, cut], capture_output=True)
    if r.returncode < 0:
        check('damaged files do not crash (%d)' % k, False, 'signal %d' % -r.returncode)
        break
else:
    check('30 damaged files do not crash', True)

print('all ok' if not fails else '%d FAILED' % fails)
sys.exit(1 if fails else 0)
