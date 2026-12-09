"""Draws the Quiver icon (rounded blue tile, white down-arrow over a tray) into res/quiver.ico.
No dependencies: shapes are rasterised with 4x4 supersampling, sizes up to 64 are stored as
32-bit BMP, 256 as PNG. Run: python res/make_icon.py"""
import os, struct, zlib

SS = 4


def inside(x, y):
    """Returns (in_tile, in_glyph) for a point in unit coordinates."""
    m, r = 0.06, 0.22
    cx, cy = min(max(x, m + r), 1 - m - r), min(max(y, m + r), 1 - m - r)
    tile = (x - cx) ** 2 + (y - cy) ** 2 <= r * r and m <= x <= 1 - m and m <= y <= 1 - m
    stem = 0.425 <= x <= 0.575 and 0.20 <= y <= 0.50
    # head: triangle (0.25,0.44) (0.75,0.44) (0.5,0.70)
    head = 0.44 <= y <= 0.70 and abs(x - 0.5) <= (0.70 - y) / 0.26 * 0.25
    tray = 0.25 <= x <= 0.75 and 0.775 <= y <= 0.845
    return tile, stem or head or tray


def render(n):
    px = []
    for j in range(n):
        row = []
        for i in range(n):
            t = g = 0
            for sj in range(SS):
                for si in range(SS):
                    a, b = inside((i + (si + .5) / SS) / n, (j + (sj + .5) / SS) / n)
                    t += a
                    g += a and b
            t /= SS * SS
            g /= SS * SS
            v = j / n  # vertical gradient #39A7FF -> #1F5FE0
            r, gg, bb = 0x39 + (0x1F - 0x39) * v, 0xA7 + (0x5F - 0xA7) * v, 0xFF + (0xE0 - 0xFF) * v
            if t > 0:
                k = g / t  # share of glyph inside the tile
                r, gg, bb = r + (255 - r) * k, gg + (255 - gg) * k, bb + (255 - bb) * k
            row.append((int(r), int(gg), int(bb), int(round(t * 255))))
        px.append(row)
    return px


def bmp(n, px):
    hdr = struct.pack("<IiiHHIIiiII", 40, n, 2 * n, 1, 32, 0, 0, 0, 0, 0, 0)
    data = b"".join(bytes((b, g, r, a)) for row in reversed(px) for r, g, b, a in row)
    mask = b"\0" * (((n + 31) // 32) * 4 * n)
    return hdr + data + mask


def png(n, px):
    raw = b"".join(b"\0" + b"".join(bytes(p) for p in row) for row in px)
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


sizes = [16, 20, 24, 32, 40, 48, 64, 256]
images = [(n, png(n, render(n)) if n >= 256 else bmp(n, render(n))) for n in sizes]
out = struct.pack("<HHH", 0, 1, len(images))
off = 6 + 16 * len(images)
for n, d in images:
    out += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(d), off)
    off += len(d)
out += b"".join(d for _, d in images)
open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "quiver.ico"), "wb").write(out)
print("wrote res/quiver.ico")
