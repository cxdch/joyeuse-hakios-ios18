#!/usr/bin/env python3
"""Generate crisp rounded IPA Installer PNG app icons using only Python's standard library."""
import math
import os
import struct
import sys
import zlib


def write_png(path, width, height, rgba):
    def chunk(tag, data):
        crc = zlib.crc32(tag + data) & 0xffffffff
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', crc)

    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * stride:(y + 1) * stride])
    ihdr = struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b'')
    with open(path, 'wb') as f:
        f.write(png)


def clamp(v, lo=0.0, hi=1.0):
    return lo if v < lo else hi if v > hi else v


def render_icon(size):
    rgba = bytearray(size * size * 4)
    for y in range(size):
        ny = (y + 0.5) / size
        # Vertical indigo-to-sky gradient background
        bg_r = int(28 + 30 * (1.0 - ny))
        bg_g = int(78 + 102 * (1.0 - ny))
        bg_b = int(216 + 34 * (1.0 - ny))
        for x in range(size):
            nx = (x + 0.5) / size
            r, g, b = bg_r, bg_g, bg_b

            # Subtle radial highlight near top center
            dx_h = (nx - 0.5) * 1.4
            dy_h = (ny - 0.22) * 1.4
            glow = max(0.0, 1.0 - math.hypot(dx_h, dy_h)) * 0.22
            r = int(min(255, r + glow * 160))
            g = int(min(255, g + glow * 180))
            b = int(min(255, b + glow * 255))

            # Draw white download tray + downward arrow with smooth anti-aliasing
            # 1) Arrow shaft: x in [0.43, 0.57], y in [0.22, 0.56]
            # 2) Arrow head triangle: apex at (0.50, 0.68), base at y=0.47, x in [0.30, 0.70]
            # 3) Rounded bottom tray: y in [0.71, 0.79], x in [0.24, 0.76] + side walls y in [0.60, 0.79]
            cov = 0.0
            for sy in (-0.25, 0.25):
                py = ny + sy / size
                for sx in (-0.25, 0.25):
                    px = nx + sx / size
                    hit = False
                    # Arrow shaft
                    if 0.435 <= px <= 0.565 and 0.22 <= py <= 0.54:
                        hit = True
                    # Arrow head
                    if 0.47 <= py <= 0.68:
                        half_w = (0.68 - py) / (0.68 - 0.47) * 0.21
                        if abs(px - 0.5) <= half_w:
                            hit = True
                    # Tray bottom bar
                    if 0.24 <= px <= 0.76 and 0.72 <= py <= 0.80:
                        hit = True
                    # Tray left & right lips
                    if ((0.24 <= px <= 0.32) or (0.68 <= px <= 0.76)) and 0.61 <= py <= 0.80:
                        hit = True
                    if hit:
                        cov += 0.25

            if cov > 0.0:
                r = int(r * (1.0 - cov) + 255 * cov)
                g = int(g * (1.0 - cov) + 255 * cov)
                b = int(b * (1.0 - cov) + 255 * cov)

            i = (y * size + x) * 4
            rgba[i] = r
            rgba[i + 1] = g
            rgba[i + 2] = b
            rgba[i + 3] = 255
    return rgba


def main():
    if len(sys.argv) != 2:
        sys.exit('usage: mkicon.py OUTDIR')
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, size in (
        ('AppIcon60x60@2x.png', 120),
        ('AppIcon60x60@3x.png', 180),
        ('AppIcon76x76@2x~ipad.png', 152),
    ):
        write_png(os.path.join(out, name), size, size, render_icon(size))


if __name__ == '__main__':
    main()
