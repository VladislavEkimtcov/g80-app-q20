#!/usr/bin/env python3
"""20 Questions launcher icon: white line art '?' in the Apps tile style (140x140 transparent PNG).

    python3 apps/q20/make_icon.py <out.png>

Uses Pillow (4x supersampled) when present, else pycairo, else a pure-Python zlib+struct renderer.
Deterministic output.
"""
import math
import struct
import sys
import zlib

SIZE = 140
SS = 4
S = SIZE * SS
LINE = 5 * SS
WHITE = (255, 255, 255, 255)


def _question_points():
    """Smooth centerline points for the question mark hook + stem."""
    pts = []
    # Upper hook arc from left-up around top to right-bottom of the curve.
    cx, cy, rx, ry = 70.0, 50.0, 22.0, 21.0
    for i in range(41):
        deg = 195.0 - i * (250.0 / 40.0)
        rad = math.radians(deg)
        pts.append((cx + rx * math.cos(rad), cy - ry * math.sin(rad)))
    # Smooth S-bend down to the stem.
    p0 = pts[-1]
    p1 = (76.0, 74.0)
    p2 = (70.0, 76.0)
    p3 = (70.0, 88.0)
    for i in range(1, 21):
        t = i / 20.0
        u = 1.0 - t
        x = u * u * u * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t * t * t * p3[0]
        y = u * u * u * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t * t * t * p3[1]
        pts.append((x, y))
    return pts


def _with_pil(out):
    from PIL import Image, ImageDraw

    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    # Thought / question badge outline matching the Apps tile line weight.
    d.rounded_rectangle([18 * SS, 14 * SS, 122 * SS, 126 * SS], radius=24 * SS, outline=WHITE, width=LINE)
    pts = [(x * SS, y * SS) for x, y in _question_points()]
    r = (6.5 * SS) / 2.0
    for i in range(len(pts) - 1):
        d.line([pts[i], pts[i + 1]], fill=WHITE, width=int(6.5 * SS))
    for x, y in (pts[0], pts[-1]):
        d.ellipse([x - r, y - r, x + r, y + r], fill=WHITE)
    dot_r = 4.6 * SS
    dx, dy = 70.0 * SS, 104.5 * SS
    d.ellipse([dx - dot_r, dy - dot_r, dx + dot_r, dy + dot_r], fill=WHITE)
    img = img.resize((SIZE, SIZE), Image.LANCZOS)
    img.save(out, optimize=True)


def _with_cairo(out):
    import cairo

    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, SIZE, SIZE)
    cr = cairo.Context(surf)
    cr.set_source_rgba(1, 1, 1, 1)
    cr.set_line_width(5.0)
    cr.set_line_cap(cairo.LINE_CAP_ROUND)
    cr.set_line_join(cairo.LINE_JOIN_ROUND)
    x0, y0, w, h, r = 18.0, 14.0, 104.0, 112.0, 24.0
    cr.new_sub_path()
    cr.arc(x0 + w - r, y0 + r, r, -math.pi / 2, 0)
    cr.arc(x0 + w - r, y0 + h - r, r, 0, math.pi / 2)
    cr.arc(x0 + r, y0 + h - r, r, math.pi / 2, math.pi)
    cr.arc(x0 + r, y0 + r, r, math.pi, 3 * math.pi / 2)
    cr.close_path()
    cr.stroke()

    pts = _question_points()
    cr.set_line_width(6.5)
    cr.move_to(*pts[0])
    for x, y in pts[1:]:
        cr.line_to(x, y)
    cr.stroke()
    cr.new_sub_path()
    cr.arc(70.0, 104.5, 4.6, 0, 2 * math.pi)
    cr.fill()
    surf.write_to_png(out)


def _dist_seg(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    l2 = dx * dx + dy * dy
    t = 0.0 if l2 == 0.0 else max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / l2))
    qx, qy = ax + t * dx, ay + t * dy
    return math.hypot(px - qx, py - qy)


def _dist_rrect_stroke(px, py, x0, y0, x1, y1, r):
    cx0, cy0, cx1, cy1 = x0 + r, y0 + r, x1 - r, y1 - r
    qx = max(cx0, min(cx1, px))
    qy = max(cy0, min(cy1, py))
    if cx0 <= px <= cx1 or cy0 <= py <= cy1:
        sd = max(x0 - px, px - x1, y0 - py, py - y1)
    else:
        sd = math.hypot(px - qx, py - qy) - r
    return abs(sd)


def _write_png_pure(out):
    pts = _question_points()
    segs = list(zip(pts[:-1], pts[1:]))
    raw = bytearray()
    for y in range(SIZE):
        raw.append(0)
        for x in range(SIZE):
            cov = 0
            for sy in (0.25, 0.75):
                py = y + sy
                for sx in (0.25, 0.75):
                    px = x + sx
                    hit = _dist_rrect_stroke(px, py, 18.0, 14.0, 122.0, 126.0, 24.0) <= 2.5
                    if not hit:
                        if math.hypot(px - 70.0, py - 104.5) <= 4.6:
                            hit = True
                        else:
                            for (ax, ay), (bx, by) in segs:
                                if _dist_seg(px, py, ax, ay, bx, by) <= 3.25:
                                    hit = True
                                    break
                    if hit:
                        cov += 1
            a = int(round(cov * 255 / 4.0))
            raw.extend((255, 255, 255, a) if a else (0, 0, 0, 0))

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", SIZE, SIZE, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(out, "wb") as f:
        f.write(png)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "icon.png"
    try:
        _with_pil(out)
    except ImportError:
        try:
            _with_cairo(out)
        except ImportError:
            _write_png_pure(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
