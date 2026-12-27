#!/usr/bin/env python3
"""progress.py -- bring the progress numbers of skyre up to date: the README's picture and numbers, and the table per area.

  python tools/progress.py --exe "<game folder>/SkyrimSE.exe"      compare every function (score.py, a few minutes), then draw
  python tools/progress.py --scores out/scores.csv                 only draw, from the results of an earlier run

Build first (tools/skyre_build.py). --build, --skyre and --jobs go to score.py. Writes into skyre/units/ (or --out DIR):
  progress.svg, progress-dark.svg   the README's picture, for light and dark pages
  progress_grid.svg                 the full map: one square per function, grouped by folder
  progress.md                       the table per area
  units.csv, column `match`         only with --match-column: `byte` for a byte-identical function, else the share of its
                                    instructions that are the same (0 to 100), empty when the build does not contain it
and into skyre/README.md (or a README.md in --out DIR, if there is one): the line below the marker `<!-- numbers:`.

Only functions with source count; units.csv lists the few that are not written yet. Needs nothing but Python.
"""
import argparse, base64, collections, csv, datetime, math, os, re, struct, subprocess, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
STATES = ("byte-identical", "ported", "close", "far", "not in the exe")
SAME = STATES[:2]           # both are byte-identical; "ported" has its body from another project (`// body: MUDCRAB (...)` in the source)
LABEL = {"byte-identical": "Byte-identical", "ported": "Byte-identical, Mudcrab", "close": "Close", "far": "Far", "not in the exe": "Not in the build"}
THEME = {
    "light": {"byte-identical": "#2da44e", "ported": "#0969da", "close": "#d4a72c", "far": "#bc4c00", "not in the exe": "#b6c0cd",
              "ink": "#1f2328", "muted": "#59636e", "faint": "#818b98", "line": "#d0d7de"},
    "dark": {"byte-identical": "#3fb950", "ported": "#4493f8", "close": "#d29922", "far": "#db6d28", "not in the exe": "#4d5868",
             "ink": "#f0f6fc", "muted": "#9198a1", "faint": "#7d8590", "line": "#3d444d"},
}
FONT = "-apple-system, BlinkMacSystemFont, 'Segoe UI', 'Noto Sans', Helvetica, Arial, sans-serif"
AREAS = ["engine", "game", "shared", "netimmerse", "middleware", "static_init", "generated", "unattributed", "unsorted"]


def area_of(source):
    p = source.split("/")
    return p[1] if len(p) > 1 else p[0]


def same(states):
    """how many of the states are byte-identical, whoever wrote the body"""
    return sum(states.count(s) for s in SAME) if isinstance(states, list) else sum(states[s] for s in SAME)


def ported(skyre):
    """the functions below a line `// body: MUDCRAB (<their file>)`, as in units.csv (0x140001000)"""
    out = set()
    for dp, _, names in os.walk(os.path.join(skyre, "src")):
        for f in names:
            if f.endswith(".cpp"):
                with open(os.path.join(dp, f), encoding="utf-8", errors="replace") as fh:
                    t = fh.read()
                for part in t.split("// body: MUDCRAB (")[1:]:
                    m = re.search(r"SKD_FN\((14[0-9a-f]{7})\)|\bsub_(14[0-9a-f]{7})\(", part)
                    if m:
                        out.add("0x" + (m[1] or m[2]))
    return out


# ------------------------------------------------------------------------------------------------ the table

def table(rows):
    """rows: (state, size, source) of every function -> the lines of a Markdown table per area"""
    count, size = collections.defaultdict(collections.Counter), collections.defaultdict(collections.Counter)
    for state, n, source in rows:
        for k in (area_of(source), "all"):
            count[k][state] += 1
            size[k][state] += n
    out = ["| Area | Functions | " + " | ".join(LABEL[s] for s in STATES) + " | Byte-identical, by size |",
           "|---" * (len(STATES) + 3) + "|"]
    for k in sorted(count, key=lambda k: (k == "all", -sum(count[k].values()))):
        c, n = count[k], sum(count[k].values())
        out.append("| %s | %d | %s | %.1f %% |" % ("**all**" if k == "all" else k, n, " | ".join("%d (%.1f %%)" % (c[s], 100 * c[s] / n) for s in STATES),
                                                   100 * same(size[k]) / max(1, sum(size[k].values()))))
    return out


def table_file(rows):
    return ("# Byte-match progress, by area\n\nMade by skyre-exe's `tools/score.py`; the states are explained in the README.\n\n"
            + "\n".join(table(rows)) + "\n")


# ------------------------------------------------------------------------------------------------ the README's picture

def pct(v):
    return "%.0f" % v if v >= 99.95 or v == 0 else "%.1f" % v


def squares(states, n):
    """n squares in the proportions of the states; the largest remainders get the last ones"""
    c = collections.Counter(states)
    exact = {s: n * c[s] / len(states) for s in STATES}
    k = {s: int(exact[s]) for s in STATES}
    for s in sorted(STATES, key=lambda s: k[s] - exact[s])[:n - sum(k.values())]:
        k[s] += 1
    return [s for s in STATES for _ in range(k[s])]


def waffle(out, x0, y0, seq, side, sq, gap, t):
    r = max(1.5, sq * 0.22)
    for i, s in enumerate(seq):
        out.append('<rect x="%.1f" y="%.1f" width="%g" height="%g" rx="%.1f" fill="%s"/>'
                   % (x0 + i % side * (sq + gap), y0 + i // side * (sq + gap), sq, sq, r, t[s]))


def donut(out, rows, t, x0, y0, width):
    """the size of the code by state: a ring, and its values below"""
    size = collections.Counter()
    for s, n, _ in rows:
        size[s] += n
    total = sum(size.values())
    R, r, sep = 104, 70, 0.012
    cx, cy, a = x0 + width / 2, y0 + R, -math.pi / 2
    for s in STATES:
        if not size[s]:
            continue
        b = a + size[s] / total * 2 * math.pi
        p, q = a + sep / 2, b - sep / 2
        big = int(q - p > math.pi)
        at = lambda rad, w: "%.2f,%.2f" % (cx + rad * math.cos(w), cy + rad * math.sin(w))
        out.append('<path d="M%s A%d,%d 0 %d 1 %s L%s A%d,%d 0 %d 0 %s Z" fill="%s"/>' % (at(R, p), R, R, big, at(R, q), at(r, q), r, r, big, at(r, p), t[s]))
        a = b
    out.append('<text x="%g" y="%g" text-anchor="middle" font-size="28" font-weight="600" fill="%s">%s %%</text>'
               % (cx, cy + 2, t["ink"], pct(100 * same(size) / total)))
    out.append('<text x="%g" y="%g" text-anchor="middle" font-size="13" fill="%s">byte-identical</text>' % (cx, cy + 24, t["muted"]))
    y = y0 + 2 * R + 34
    for s in STATES:
        if not size[s]:
            continue
        out.append('<rect x="%g" y="%g" width="12" height="12" rx="3" fill="%s"/>' % (x0, y - 11, t[s]))
        out.append('<text x="%g" y="%g" font-size="14" fill="%s">%s</text>' % (x0 + 20, y, t["ink"], LABEL[s]))
        out.append('<text x="%g" y="%g" text-anchor="end" font-size="14" font-weight="600" fill="%s">%s %%</text>'
                   % (x0 + width, y, t["ink"], pct(100 * size[s] / total)))
        y += 26
    out.append('<text x="%g" y="%g" font-size="12" fill="%s">%.1f MB of code in total</text>' % (x0, y + 6, t["faint"], total / 1e6))


def picture(rows, t):
    sq, gap, col_gap, row_gap, top, right = 9, 2.5, 34, 22, 34, 240
    tile_w = 10 * sq + 9 * gap
    tile_h = tile_w + 58
    hero = 3 * tile_h + 2 * row_gap - 58                            # the big square is as tall as three rows, minus its own text
    W = int(hero + 48 + 3 * tile_w + 2 * col_gap + 2 + 56 + right)
    H = int(top + 3 * tile_h + 2 * row_gap + 2)
    out = ['<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d" font-family="%s">' % (W, H, W, H, FONT),
           '<text x="0" y="17" font-size="14" font-weight="600" fill="%s">By number of functions</text>' % t["ink"]]
    states = [s for s, _, _ in rows]
    waffle(out, 0, top, squares(states, 400), 20, round((hero - 19 * gap) / 20, 2), gap, t)
    y = top + hero + 34
    out.append('<text x="0" y="%g" font-size="30" font-weight="600" fill="%s">%s %%<tspan font-size="14" font-weight="400" fill="%s" dx="8">byte-identical</tspan></text>'
               % (y, t["ink"], pct(100 * same(states) / len(states)), t["muted"]))
    out.append('<text x="0" y="%g" font-size="13" fill="%s">Whole executable · %s functions</text>' % (y + 22, t["faint"], format(len(states), ",")))
    by = collections.defaultdict(list)
    for s, _, source in rows:
        by[area_of(source)].append(s)
    names = [a for a in AREAS if a in by] + sorted(a for a in by if a not in AREAS)
    for i, name in enumerate(names[:9]):
        x0, y0 = hero + 48 + i % 3 * (tile_w + col_gap), top + i // 3 * (tile_h + row_gap)
        waffle(out, x0, y0, squares(by[name], 100), 10, sq, gap, t)
        out.append('<text x="%g" y="%g" font-size="19" font-weight="600" fill="%s">%s %%<tspan font-size="13" font-weight="500" fill="%s" dx="7">%s</tspan></text>'
                   % (x0, y0 + tile_w + 24, t["ink"], pct(100 * same(by[name]) / len(by[name])), t["muted"], name))
        out.append('<text x="%g" y="%g" font-size="12" fill="%s">%s functions</text>' % (x0, y0 + tile_w + 42, t["faint"], format(len(by[name]), ",")))
    x = hero + 48 + 3 * tile_w + 2 * col_gap + 56
    out.append('<line x1="%g" y1="4" x2="%g" y2="%d" stroke="%s" stroke-width="1"/>' % (x - 28, x - 28, H - 4, t["line"]))
    out.append('<text x="%g" y="17" font-size="14" font-weight="600" fill="%s">By code size in bytes</text>' % (x, t["ink"]))
    used = len(set(states))
    donut(out, rows, t, x, top + max(0, (3 * tile_h + 2 * row_gap - (2 * 104 + 34 + 26 * used + 6)) / 2), right)
    return "\n".join(out + ["</svg>"]) + "\n"


# ------------------------------------------------------------------------------------------------ the full map

def png(w, h, rows):
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    raw = b"".join(b"\0" + bytes(r) for r in rows)
    pal = b"\xff\xff\xff" + b"".join(bytes.fromhex(THEME["light"][s][1:]) for s in STATES)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 3, 0, 0, 0)) + chunk(b"PLTE", pal)
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def full_map(rows, cols=400, cell=3):
    """each folder is a block of squares, its states sorted; the blocks of an area are packed in shelves"""
    pitch, grid, labels = cell + 1, [], []
    by = collections.defaultdict(lambda: collections.defaultdict(list))
    for s, _, source in rows:
        by[area_of(source)][os.path.dirname(source)].append(STATES.index(s))
    for name in [a for a in AREAS if a in by] + sorted(a for a in by if a not in AREAS):
        n = sum(len(x) for x in by[name].values())
        ident = sum(i < len(SAME) for x in by[name].values() for i in x)
        if grid:
            grid.append([None] * cols)
        labels.append((len(grid), "%s  (%s functions, %.0f %% byte-identical)" % (name, format(n, ","), 100 * ident / n)))
        grid += [[None] * cols for _ in range(4)]
        blocks = []
        for folder, st in by[name].items():
            w = min(cols, math.ceil(math.sqrt(len(st) * 2)))        # wider than tall
            blocks.append((-math.ceil(len(st) / w), -w, folder, sorted(st)))
        x, shelf = cols + 1, 0
        for h, w, _, st in sorted(blocks):
            h, w = -h, -w
            if x + w > cols:                                        # a new shelf; the first block in it is the tallest
                if shelf:
                    grid.append([None] * cols)
                x, shelf, y0 = 0, h, len(grid)
                grid += [[None] * cols for _ in range(h)]
            for i, s in enumerate(st):
                grid[y0 + i // w][x + i % w] = s
            x += w + 1
    W, H = cols * pitch + 1, len(grid) * pitch + 1
    pix = [bytearray(W) for _ in range(H)]
    for gy, line in enumerate(grid):
        r = pix[gy * pitch + 1]
        for gx, s in enumerate(line):
            if s is not None:
                r[gx * pitch + 1:gx * pitch + 1 + cell] = bytes([s + 1]) * cell
        for k in range(1, cell):
            pix[gy * pitch + 1 + k] = r
    top, t = 28, THEME["light"]
    out = ['<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d" font-family="%s" font-size="12">' % (W, H + top, W, H + top, FONT),
           '<rect width="%d" height="%d" fill="#fff"/>' % (W, H + top),
           '<image x="0" y="%d" width="%d" height="%d" href="data:image/png;base64,%s"/>' % (top, W, H, base64.b64encode(png(W, H, pix)).decode())]
    x = 4
    for s in STATES:
        out.append('<rect x="%d" y="8" width="12" height="12" fill="%s"/>' % (x, t[s]))
        out.append('<text x="%d" y="18" fill="%s">%s</text>' % (x + 16, t["ink"], LABEL[s]))
        x += 34 + 7 * len(LABEL[s])
    for gy, text in labels:
        out.append('<text x="4" y="%d" fill="%s" font-weight="600">%s</text>' % (top + 13 + gy * pitch, t["ink"], text))
    return "\n".join(out + ["</svg>"]) + "\n"


# ------------------------------------------------------------------------------------------------

def match_column(path, score):
    with open(path, encoding="utf-8", newline="") as fh:
        text = fh.read()
    rows = list(csv.DictReader(text.splitlines()))
    head = [c for c in rows[0] if c != "match"] + ["match"]
    for r in rows:
        state, share = score.get(r["va"], ("", ""))
        r["match"] = "byte" if state == STATES[0] else "%.0f" % math.floor(float(share)) if state in ("close", "far") else ""
    with open(path, "w", encoding="utf-8", newline="") as fh:
        w = csv.DictWriter(fh, head, lineterminator="\r\n" if "\r\n" in text[:400] else "\n")
        w.writeheader()
        w.writerows(rows)


def readme_line(rows, day):
    count, size = collections.Counter(), collections.Counter()
    for s, n, _ in rows:
        count[s] += 1
        size[s] += n
    a, b = sum(count.values()), sum(size.values())
    return ("**%.1f %%** of the %s functions with source are byte-identical, **%.1f %%** of the code by size (build of %d %s)."
            % (100 * same(count) / a, format(a, ","), 100 * same(size) / b, day.day, day.strftime("%B %Y")))


def readme(path, line):
    with open(path, encoding="utf-8", newline="") as fh:
        t = fh.read()
    u, n = re.subn(r"(<!-- numbers:[^\n]*-->\r?\n)[^\r\n]*", lambda m: m.group(1) + line, t)
    if n != 1:
        sys.exit("progress: %s has no line `<!-- numbers: ... -->` for the numbers" % path)
    with open(path, "w", encoding="utf-8", newline="") as fh:
        fh.write(u)
    print("wrote the numbers into %s" % path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--exe", help="your SkyrimSE.exe (1.7.104): run score.py first")
    g.add_argument("--scores", help="only draw, from a file that score.py --csv wrote")
    ap.add_argument("--build", default=os.path.join(ROOT, "out", "boot.exe"), help="our build; its .map must lie next to it")
    ap.add_argument("--jobs", type=int, help="how many processes score.py uses")
    ap.add_argument("--date", type=datetime.date.fromisoformat, help="day of the build, 2026-12-31 (default: the date of the --build file)")
    ap.add_argument("--skyre", default=os.path.join(ROOT, "skyre"), help="the SkyRE source checkout")
    ap.add_argument("--out", help="write the pictures and the table here instead of <skyre>/units")
    ap.add_argument("--match-column", action="store_true", help="also write the column `match` of units.csv")
    a = ap.parse_args()
    if a.exe:
        a.scores = os.path.join(ROOT, "out", "scores.csv")
        os.makedirs(os.path.dirname(a.scores), exist_ok=True)
        r = subprocess.run([sys.executable, os.path.join(HERE, "score.py"), "--exe", a.exe, "--build", a.build, "--skyre", a.skyre, "--csv", a.scores]
                           + (["--jobs", str(a.jobs)] if a.jobs else []))
        if r.returncode:
            return r.returncode
    with open(a.scores, encoding="utf-8", newline="") as fh:
        S = list(csv.DictReader(fh))
    if not S or "state" not in S[0]:
        sys.exit("progress: %s does not come from score.py --csv" % a.scores)
    theirs = ported(a.skyre)
    rows = [("ported" if r["state"] == STATES[0] and r["va"] in theirs else r["state"], int(r["size"] or 0), r["source"]) for r in S]
    units = os.path.join(a.skyre, "units")
    out = a.out or units
    os.makedirs(out, exist_ok=True)
    for name, text in (("progress.svg", picture(rows, THEME["light"])), ("progress-dark.svg", picture(rows, THEME["dark"])),
                       ("progress_grid.svg", full_map(rows)), ("progress.md", table_file(rows))):
        with open(os.path.join(out, name), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
        print("wrote %s" % os.path.join(out, name))
    page = os.path.join(a.out or a.skyre, "README.md")
    if not a.out or os.path.exists(page):
        if not a.date and not os.path.exists(a.build):
            sys.exit("progress: --date is needed for the README: there is no %s" % a.build)
        readme(page, readme_line(rows, a.date or datetime.date.fromtimestamp(os.path.getmtime(a.build))))
    if a.match_column:
        match_column(os.path.join(units, "units.csv"), {r["va"]: (r["state"], r["same_instructions_pct"]) for r in S})
        print("wrote the column `match` of %s" % os.path.join(units, "units.csv"))
    print(table(rows)[-1])
    return 0


if __name__ == "__main__":
    sys.exit(main())
