#!/usr/bin/env python3
"""Generate crisp Tokyo Night iLinux AppIcon PNGs (stdlib only, zero deps)."""
import math, os, struct, sys, zlib

def write_png(path, w, h, rgb_bytes):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(rgb_bytes[y * stride:(y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)

def dist_seg(px, py, x1, y1, x2, y2):
    dx, dy = x2 - x1, y2 - y1
    l2 = dx * dx + dy * dy
    if l2 == 0:
        return math.hypot(px - x1, py - y1)
    t = max(0.0, min(1.0, ((px - x1) * dx + (py - y1) * dy) / l2))
    return math.hypot(px - (x1 + t * dx), py - (y1 + t * dy))

def render_icon(size):
    buf = bytearray(size * size * 3)
    s = float(size)
    # Prompt '>' and cursor '_' coordinates in normalized [0..1]
    thick = 0.068
    for y in range(size):
        ny = (y + 0.5) / s
        for x in range(size):
            nx = (x + 0.5) / s
            # Deep Tokyo Night diagonal gradient background
            g = 0.5 * nx + 0.5 * ny
            r = 15.0 + 14.0 * g
            gr = 17.0 + 22.0 * g
            b = 29.0 + 36.0 * g

            # Subtle inner terminal window frame
            bx = abs(nx - 0.5)
            by = abs(ny - 0.5)
            frame_d = max(bx, by)
            if 0.395 <= frame_d <= 0.42:
                r, gr, b = r * 0.6 + 50, gr * 0.6 + 65, b * 0.6 + 110

            # Soft cyan/blue glow near center
            glow = math.exp(-((nx - 0.5) ** 2 + (ny - 0.52) ** 2) * 8.0)
            r += 18.0 * glow
            gr += 32.0 * glow
            b += 65.0 * glow

            # '>' prompt chevron in bright Tokyo Night blue (#7AA2F7)
            d1 = dist_seg(nx, ny, 0.24, 0.34, 0.46, 0.50)
            d2 = dist_seg(nx, ny, 0.46, 0.50, 0.24, 0.66)
            dg = min(d1, d2)
            if dg < thick * 0.5 + 1.2 / s:
                a = max(0.0, min(1.0, (thick * 0.5 + 0.8 / s - dg) * s * 0.65))
                r = r * (1 - a) + 122.0 * a
                gr = gr * (1 - a) + 162.0 * a
                b = b * (1 - a) + 247.0 * a

            # '_' blinking bar in Tokyo Night mint green (#9ECE6A)
            du = dist_seg(nx, ny, 0.53, 0.64, 0.77, 0.64)
            if du < thick * 0.48 + 1.2 / s:
                a = max(0.0, min(1.0, (thick * 0.48 + 0.8 / s - du) * s * 0.65))
                r = r * (1 - a) + 158.0 * a
                gr = gr * (1 - a) + 206.0 * a
                b = b * (1 - a) + 106.0 * a

            # Top-left macOS/Linux traffic-light accent dots
            for cx, col in [(0.22, (247, 118, 142)), (0.30, (224, 175, 104)), (0.38, (158, 206, 106))]:
                dc = math.hypot(nx - cx, ny - 0.19)
                if dc < 0.028 + 1.0 / s:
                    a = max(0.0, min(1.0, (0.028 + 0.6 / s - dc) * s * 0.7))
                    r = r * (1 - a) + col[0] * a
                    gr = gr * (1 - a) + col[1] * a
                    b = b * (1 - a) + col[2] * a

            idx = (y * size + x) * 3
            buf[idx]     = max(0, min(255, int(r)))
            buf[idx + 1] = max(0, min(255, int(gr)))
            buf[idx + 2] = max(0, min(255, int(b)))
    return buf

def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(out_dir, exist_ok=True)
    specs = [
        ("AppIcon60x60@2x.png", 120),
        ("AppIcon60x60@3x.png", 180),
        ("AppIcon76x76@2x.png", 152),
    ]
    for name, sz in specs:
        write_png(os.path.join(out_dir, name), sz, sz, render_icon(sz))
    print(f"[icons] generated {len(specs)} PNGs in {out_dir}")

if __name__ == "__main__":
    main()
