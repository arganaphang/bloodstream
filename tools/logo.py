#!/usr/bin/env python3
"""Draws the logo, a blood drop with a pedal knob in it, on a 64x64 pixel grid.

Writes docs/logo.png (1024x1024). With --icns it also rebuilds native/Bloodstream.icns (macOS).
"""
import math, os, struct, subprocess, sys, tempfile, zlib

N, SCALE = 64, 16
BAYER = [0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]
px = [[None] * N for _ in range(N)]


def tone(x, y, t, ramp):
    """Picks a colour from a dark-to-light ramp, dithering between neighbours."""
    t = min(max(t, 0), 0.999) * (len(ramp) - 1)
    i = int(t)
    return ramp[i + (t - i > (BAYER[(y & 3) * 4 + (x & 3)] + 0.5) / 16)]


def put(x, y, c):
    if 0 <= x < N and 0 <= y < N:
        px[y][x] = c


# Plate with stepped corners, sized to the macOS icon grid.
LO, HI, R = 6, 57, 11
for y in range(LO, HI + 1):
    for x in range(LO, HI + 1):
        dx = max(LO + R - x, x - (HI - R), 0)
        dy = max(LO + R - y, y - (HI - R), 0)
        d = math.hypot(dx, dy)
        if d > R + 0.3:
            continue
        glow = 0.75 - math.hypot(x - 31.5, y - 34) / 42
        put(x, y, tone(x, y, glow, [0x17141E, 0x2A2030, 0x46283A, 0x5E2C40]))
        if d > R - 0.8 or x in (LO, HI) or y in (LO, HI):
            put(x, y, 0x6A6078 if y < 30 else 0x0E0C12)

# The drop.
CX, CY, RAD, TIP = 31.5, 37.5, 14.5, 10
for y in range(TIP, 53):
    if y <= CY:
        half = RAD * math.sin((y - TIP + 0.6) / (CY - TIP + 0.6) * math.pi / 2) ** 1.6
    else:
        half = math.sqrt(max(RAD ** 2 - (y - CY) ** 2, 0))
    for x in range(N):
        off = abs(x - CX)
        if off > half + 0.2:
            continue
        light = 0.62 - (x - CX) / 38 - (y - CY) / 60
        edge = off > half - 1 or y > CY + RAD - 1.2
        put(x, y, 0x3E0612 if edge else tone(x, y, light, [0x7A0C22, 0xB3162F, 0xFF3B4E, 0xFF8A86]))
for x, y in [(27, 22), (26, 23), (26, 24), (25, 25), (25, 26), (24, 27), (24, 28)]:
    put(x, y, 0xFFE2DC)

# Knob, travel ticks and pointer.
for i in range(11):
    a = math.radians(135 + 27 * i)
    put(round(CX + math.cos(a) * 11.4), round(CY + 0.5 + math.sin(a) * 11.4), 0xFFD9A0 if i <= 7 else 0x5A0A1A)
for y in range(27, 50):
    for x in range(20, 44):
        fx, fy = x - CX, y - CY - 0.5
        d = math.hypot(fx, fy)
        if d > 8.9:
            continue
        light = 0.5 - (fx + fy) / 25
        put(x, y, 0x0A080E if d > 7.9 else tone(x, y, light * 0.9 if d > 6 else 0.3 + light * 0.4, [0x15131B, 0x35313F, 0x6A6478, 0xA9A4B8]))
a = math.radians(135 + 27 * 7)
for i in range(3, 15):
    x, y = CX + math.cos(a) * i / 2, CY + 0.5 + math.sin(a) * i / 2
    put(math.floor(x), math.floor(y), 0xFFF0D0)
    put(math.floor(x) + 1, math.floor(y), 0xFFF0D0)


def png(path):
    rows = b""
    for row in px:
        line = b"".join((b"\0\0\0\0" if c is None else struct.pack(">I", c << 8 | 255)) * SCALE for c in row)
        rows += (b"\0" + line) * SCALE
    size = N * SCALE

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    head = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head) + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
logo = os.path.join(root, "docs", "logo.png")
png(logo)
if "--icns" in sys.argv:
    with tempfile.TemporaryDirectory() as tmp:
        folder = os.path.join(tmp, "Bloodstream.iconset")
        os.mkdir(folder)
        for s in (16, 32, 128, 256, 512):
            for k, tag in ((1, ""), (2, "@2x")):
                out = os.path.join(folder, f"icon_{s}x{s}{tag}.png")
                subprocess.run(["sips", "-z", str(s * k), str(s * k), logo, "--out", out], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["iconutil", "-c", "icns", folder, "-o", os.path.join(root, "native", "Bloodstream.icns")], check=True)
