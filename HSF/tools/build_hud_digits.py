# Makes src/hud_digits.inc: the HUD number style's digits (Barlow Condensed Medium, SIL Open Font License, third_party/barlow) as plain shapes, so
# HSF can draw them at any size inside a game. ReShade's own font is a small bitmap that blurs when scaled up.
# Usage: python tools/build_hud_digits.py
# Each glyph becomes flat-topped quads that fill it (ui.cpp turns them into pixels, once per size). All numbers are in font units, y down from the top of the
# capitals; the capitals' height is HUD_CAP.
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FONT = ROOT / "third_party" / "barlow" / "BarlowCondensed-Medium.ttf"
CHARS = "0123456789.xOF-"
STEPS = 4  # straight pieces per curve

data = FONT.read_bytes()
tables = {}
for i in range(struct.unpack(">H", data[4:6])[0]):
    tag, _, offset, length = struct.unpack(">4sIII", data[12 + i * 16 : 28 + i * 16])
    tables[tag.decode()] = offset
long_loca = struct.unpack(">h", data[tables["head"] + 50 : tables["head"] + 52])[0] == 1
metrics = struct.unpack(">H", data[tables["hhea"] + 34 : tables["hhea"] + 36])[0]
CAP = struct.unpack(">h", data[tables["OS/2"] + 88 : tables["OS/2"] + 90])[0]


def glyph_of(code):
    cmap = tables["cmap"]
    for i in range(struct.unpack(">H", data[cmap + 2 : cmap + 4])[0]):
        at = cmap + struct.unpack(">I", data[cmap + 8 + i * 8 : cmap + 12 + i * 8])[0]
        if struct.unpack(">H", data[at : at + 2])[0] != 4:
            continue
        n = struct.unpack(">H", data[at + 6 : at + 8])[0] // 2
        read = lambda o, f: struct.unpack(">%d%s" % (n, f), data[o : o + n * 2])
        ends, starts = read(at + 14, "H"), read(at + 16 + n * 2, "H")
        deltas, ranges = read(at + 16 + n * 4, "h"), read(at + 16 + n * 6, "H")
        for k in range(n):
            if starts[k] <= code <= ends[k]:
                if ranges[k] == 0:
                    return (code + deltas[k]) & 0xFFFF
                o = at + 16 + n * 6 + k * 2 + ranges[k] + (code - starts[k]) * 2
                return (struct.unpack(">H", data[o : o + 2])[0] + deltas[k]) & 0xFFFF
    raise SystemExit("no glyph for U+%04X" % code)


def advance(glyph):
    at = tables["hmtx"] + min(glyph, metrics - 1) * 4
    return struct.unpack(">H", data[at : at + 2])[0]


def contours(glyph):
    size = 4 if long_loca else 2
    at = tables["loca"] + glyph * size
    start, end = struct.unpack(">2I" if long_loca else ">2H", data[at : at + size * 2])
    if not long_loca:
        start, end = start * 2, end * 2
    if start == end:
        return []
    p = tables["glyf"] + start
    count = struct.unpack(">h", data[p : p + 2])[0]
    if count < 0:  # made of other glyphs
        p += 10
        out = []
        while True:
            flags, part = struct.unpack(">2H", data[p : p + 4])
            p += 4
            dx, dy = struct.unpack(">2h" if flags & 1 else ">2b", data[p : p + (4 if flags & 1 else 2)])
            p += 4 if flags & 1 else 2
            if flags & (8 | 64 | 128):
                raise SystemExit("a scaled part is not handled")
            out += [[(x + dx, y + dy) for x, y in c] for c in contours(part)]
            if not flags & 32:
                return out
    ends = struct.unpack(">%dH" % count, data[p + 10 : p + 10 + count * 2])
    p += 10 + count * 2
    p += 2 + struct.unpack(">H", data[p : p + 2])[0]
    total = ends[-1] + 1
    flags = []
    while len(flags) < total:
        f = data[p]
        p += 1
        flags.append(f)
        if f & 8:
            flags += [f] * data[p]
            p += 1

    def axis(p, short, same):
        out, v = [], 0
        for f in flags:
            if f & short:
                v += data[p] if f & same else -data[p]
                p += 1
            elif not f & same:
                v += struct.unpack(">h", data[p : p + 2])[0]
                p += 2
            out.append(v)
        return out, p

    xs, p = axis(p, 2, 16)
    ys, p = axis(p, 4, 32)
    out, first = [], 0
    for last in ends:
        points = [(xs[i], ys[i], flags[i] & 1) for i in range(first, last + 1)]
        first = last + 1
        whole = []  # with the on-curve points the font leaves out between two control points
        for i, a in enumerate(points):
            b = points[(i + 1) % len(points)]
            whole.append(a)
            if not a[2] and not b[2]:
                whole.append(((a[0] + b[0]) / 2, (a[1] + b[1]) / 2, 1))
        while not whole[0][2]:
            whole.append(whole.pop(0))
        flat = []
        for i, a in enumerate(whole):
            if a[2]:
                flat.append((a[0], a[1]))
                continue
            s, e = whole[i - 1], whole[(i + 1) % len(whole)]
            for k in range(1, STEPS):
                t = k / STEPS
                flat.append(tuple((1 - t) ** 2 * s[j] + 2 * t * (1 - t) * a[j] + t * t * e[j] for j in (0, 1)))
        out.append(flat)
    return out


def quads(shape):
    edges = []
    for c in shape:
        for i, a in enumerate(c):
            b = c[(i + 1) % len(c)]
            if a[1] != b[1]:
                edges.append((a, b) if a[1] < b[1] else (b, a))
    levels = sorted({y for c in shape for _, y in c})
    out = []
    for top, low in zip(levels, levels[1:]):
        x_at = lambda e, y: e[0][0] + (e[1][0] - e[0][0]) * (y - e[0][1]) / (e[1][1] - e[0][1])
        across = sorted((e for e in edges if e[0][1] <= top and e[1][1] >= low), key=lambda e: x_at(e, (top + low) / 2))
        for left, right in zip(across[::2], across[1::2]):
            out.append((top, low, x_at(left, top), x_at(right, top), x_at(left, low), x_at(right, low)))
    return out


lines = [
    "// Made by tools/build_hud_digits.py from third_party/barlow/BarlowCondensed-Medium.ttf (Copyright 2017 The Barlow Project Authors,",
    "// SIL Open Font License 1.1, third_party/barlow/OFL.txt). Do not edit by hand.",
    "constexpr float HUD_CAP = %d.f;" % CAP,
]
glyph_lines = []
all_quads = []
for ch in CHARS:
    glyph = glyph_of(ord(ch))
    shape = []
    for c in contours(glyph):
        flat = []
        for x, y in c:
            q = (round(x), round(CAP - y))
            if not flat or flat[-1] != q:
                flat.append(q)
        if flat[0] == flat[-1]:
            flat.pop()
        shape.append(flat)
    filled = quads(shape)
    glyph_lines.append("    {'%s', %d, %d, %d}," % (ch, advance(glyph), len(all_quads), len(filled)))
    all_quads += filled


def rows(values, per):
    return ["    " + " ".join(values[i : i + per]) for i in range(0, len(values), per)]


lines += ["// Filling: top y, low y, then the left and right x at the top and at the low edge.", "constexpr int16_t HUD_QUADS[][6] = {"]
lines += rows(["{%s}," % ", ".join(str(round(v)) for v in q) for q in all_quads], 5) + ["};"]
lines += ["struct HudGlyph {", "  char ch;", "  uint16_t advance, quad, quads;", "};", "constexpr HudGlyph HUD_GLYPHS[] = {"] + glyph_lines + ["};", ""]
(ROOT / "src" / "hud_digits.inc").write_text("\n".join(lines), encoding="utf-8", newline="\n")
print("%d quads" % len(all_quads))
