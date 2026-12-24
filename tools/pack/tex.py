#!/usr/bin/env python3
"""Replacement textures for the player's pack: <game dir>/pack/<model>/<texture>.tex.

  tex.py in.png out.tex          a PNG (8-bit RGB or RGBA, any power-of-two size up to 512)
  tex.py --test W H out.tex      a test pattern (to see that the replacement is used)

The model and texture names are the ones in the game's files; the PSP log lists every replaced
texture ("pack: model/texture WxH in place of ..."). Format: "PTX1", u16 width, u16 height, then
width*height ABGR8888 texels, top row first.
"""
import struct, sys, zlib


def read_png(path):
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    i, idat, plte, trns = 8, b"", None, None
    while i < len(d):
        n = struct.unpack(">I", d[i:i + 4])[0]
        t, c = d[i + 4:i + 8], d[i + 8:i + 8 + n]
        if t == b"IHDR":
            w, h, bd, ct, _, _, il = struct.unpack(">IIBBBBB", c)
            assert bd == 8 and il == 0, "8-bit, non-interlaced PNGs only"
        elif t == b"IDAT":
            idat += c
        elif t == b"PLTE":
            plte = c
        elif t == b"tRNS":
            trns = c
        i += 12 + n
    bpp = {2: 3, 6: 4, 3: 1, 0: 1, 4: 2}[ct]
    raw = zlib.decompress(idat)
    stride = w * bpp
    rows, prev = [], bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    px = []
    for line in rows:
        for x in range(w):
            if ct == 2: r, g, b, a = line[3 * x], line[3 * x + 1], line[3 * x + 2], 255
            elif ct == 6: r, g, b, a = line[4 * x:4 * x + 4]
            elif ct == 3:
                k = line[x]
                r, g, b = plte[3 * k:3 * k + 3]
                a = trns[k] if trns and k < len(trns) else 255
            elif ct == 0: r = g = b = line[x]; a = 255
            else: r = g = b = line[2 * x]; a = line[2 * x + 1]
            px.append((r, g, b, a))
    return w, h, px


def write_tex(path, w, h, px):
    assert w == 1 << (w.bit_length() - 1) and h == 1 << (h.bit_length() - 1) and 8 <= w <= 512 and 8 <= h <= 512, \
        "width and height must be powers of two from 8 to 512"
    out = bytearray(b"PTX1" + struct.pack("<HH", w, h))
    for r, g, b, a in px:
        out += bytes((r, g, b, a))
    open(path, "wb").write(out)


def main():
    if sys.argv[1] == "--test":
        w, h, out = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
        px = []
        for y in range(h):
            for x in range(w):
                cell = ((x * 8 // w) + (y * 8 // h)) & 1
                px.append((255, 40, 200, 255) if cell else (255, 230, 40, 255))
        write_tex(out, w, h, px)
    else:
        w, h, px = read_png(sys.argv[1])
        write_tex(sys.argv[2], w, h, px)


if __name__ == "__main__":
    main()
