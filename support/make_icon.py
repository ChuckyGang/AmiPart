#!/usr/bin/env python3
"""
Make the program's Workbench icon: a GlowIcon in colour, and the plain
4-colour icon that systems without GlowIcons show.

  make_icon.py <output.info> [--image <name>] [--stack <bytes>]
               [--project <default tool>] [--tooltypes <tooltype>...]

The GlowIcon is support/<name>.png and support/<name>_sel.png (selected);
the name is "icon" unless --image says otherwise.  The plain icon is
support/<name>_old.png, or else icon_old.png; selected it has black and white
swapped.  With --project it is a
project icon that starts the default tool.
"""
import argparse, os, struct
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
WB = ((170, 170, 170), (0, 0, 0), (255, 255, 255), (102, 136, 187))   # the four Workbench colours


def planar(im):
    """struct Image and its two bitplanes, in the Workbench colours."""
    w, h = im.size
    px, words, planes = im.load(), (w + 15) // 16, [bytearray(), bytearray()]

    def near(p):
        return 0 if p[3] < 128 else min(range(4), key=lambda i: sum((a - b) ** 2 for a, b in zip(p, WB[i])))
    for y in range(h):
        row = [near(px[x, y]) for x in range(w)] + [0] * 16
        for n in (0, 1):
            for k in range(words):
                planes[n] += struct.pack('>H', sum(((row[k * 16 + b] >> n) & 1) << (15 - b) for b in range(16)))
    return struct.pack('>hhhhhIBBI', 0, 0, w, h, 2, 1, 3, 0, 0) + bytes(planes[0] + planes[1])


def imag(im):
    """The IMAG chunk's contents (not compressed) and the palette's size.
    Colour 0 is the transparent one."""
    w, h = im.size
    px = im.load()
    solid = b''.join(bytes(px[x, y][:3]) for y in range(h) for x in range(w) if px[x, y][3] >= 128)
    q = Image.frombytes('RGB', (len(solid) // 3, 1), solid).quantize(31, method=Image.MEDIANCUT, dither=Image.NONE)
    idx = q.tobytes()
    n = max(idx) + 1
    pal, it = bytes(WB[0]) + bytes(q.getpalette()[:3 * n]), iter(idx)
    pix = bytes(next(it) + 1 if px[x, y][3] >= 128 else 0 for y in range(h) for x in range(w))
    return struct.pack('>BBBBBBHH', 0, n, 3, 0, 0, 5, len(pix) - 1, len(pal) - 1) + pix + pal, len(pal)


def chunk(name, d):
    return name + struct.pack('>I', len(d)) + d + b'\0' * (len(d) & 1)


def string(s):
    b = s.encode('latin-1') + b'\0'
    return struct.pack('>I', len(b)) + b


def swapped(im):
    """Black for white and white for black."""
    swap = {WB[1]: WB[2], WB[2]: WB[1]}
    out = im.copy()
    px = out.load()
    for y in range(im.height):
        for x in range(im.width):
            p = px[x, y]
            px[x, y] = swap.get(p[:3], p[:3]) + p[3:]
    return out


def build(normal, selected, old, tool=None, tooltypes=(), stack=8192):
    w, h = old.size
    out = struct.pack('>HH', 0xE310, 1)
    out += struct.pack('>IhhHHHHHIIIIIHI', 0, 0, 0, w, h, 6, 3, 1, 1, 1, 0, 0, 0, 0, 1)    # struct Gadget; the last 1: OS 2+
    out += bytes([4 if tool else 3, 0])                                                 # WBPROJECT or WBTOOL
    out += struct.pack('>IIIIIII', bool(tool), bool(tooltypes), 0x80000000, 0x80000000, 0, 0, stack)
    assert len(out) == 78
    out += planar(old) + planar(swapped(old))
    if tool:
        out += string(tool)
    if tooltypes:
        out += struct.pack('>I', (len(tooltypes) + 1) * 4) + b''.join(string(t) for t in tooltypes)
    (a, pa), (b, pb) = imag(normal), imag(selected)
    w, h = normal.size
    face = struct.pack('>BBBBH', w - 1, h - 1, 0, 0x11, max(pa, pb) - 1)
    return out + chunk(b'FORM', b'ICON' + chunk(b'FACE', face) + chunk(b'IMAG', a) + chunk(b'IMAG', b))


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('output')
    p.add_argument('--image', default='icon')
    p.add_argument('--stack', type=int, default=8192)
    p.add_argument('--project')
    p.add_argument('--tooltypes', nargs='*', default=[])
    o = p.parse_args()
    old = o.image + '_old' if os.path.exists(os.path.join(HERE, o.image + '_old.png')) else 'icon_old'
    pics = [Image.open(os.path.join(HERE, n + '.png')).convert('RGBA') for n in (o.image, o.image + '_sel', old)]
    data = build(*pics, o.project, o.tooltypes, o.stack)
    os.makedirs(os.path.dirname(os.path.abspath(o.output)), exist_ok=True)
    with open(o.output, 'wb') as f:
        f.write(data)
    print('Written %s (%d bytes)' % (o.output, len(data)))
