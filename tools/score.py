#!/usr/bin/env python3
"""score.py -- how close is the build to the original? Every function of out/boot.exe against YOUR SkyrimSE.exe.

  python tools/score.py --exe "<game folder>/SkyrimSE.exe"                   the whole game: totals per area
  python tools/score.py --exe ... --csv out/scores.csv --md out/progress.md  ... and per function / as a table
  python tools/score.py --exe ... --fn 140eec1a0                              one function: original and ours, side by side

Build first (tools/skyre_build.py). Needs capstone, a disassembler: pip install capstone

The states (skyre's README shows the same ones)
  byte-identical   the same instructions as the original. Only addresses may differ: the linker decides where things are.
                   (skyre/tools/codehash.py says which fields that are; `check.py --match` there uses the same rule)
  close            at least 90 % of the instructions are the same, in the same order
  far              less than that
  not in the exe   has source, but the linker left it out because nothing in the game uses it
Functions without source, and the exception clean-up code that the compiler makes by itself, are not counted.

tools/progress.py draws the pictures and the table of skyre's README from the --csv file.

A function that is not identical can still be right: the compiler has many ways to write the same thing.
Everything --csv and --fn print about the original's code is for you only. Never put it into a commit, an issue or a pull request.
"""
import argparse, bisect, csv, os, re, struct, sys, time
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path[:0] = [HERE, os.path.join(HERE, "core")]
CLOSE = 90.0


class Code:
    """a PE image with the sizes of its functions"""
    def __init__(self, path):
        from pe import Image
        self.img = img = Image(path)
        self.base = img.image_base
        rva, n = img.dirs[3]                                          # .pdata: begin, end, unwind info
        rec = sorted((b, e, u) for b, e, u in struct.iter_unpack("<III", img.read(rva, n // 12 * 12)) if e > b)
        unwind = {b: u for b, _, u in rec}

        def head(b):
            """the start of the function: a long function has several records, and each of the later ones names the one before"""
            for _ in range(64):
                u = unwind.get(b)
                h = img.read(u, 4) if u and not u & 1 else b"\0\0\0\0"
                if not h[0] >> 3 & 4:
                    break
                b = struct.unpack("<I", img.read(u + 4 + 2 * ((h[2] + 1) & ~1), 4))[0]
            return b
        self.size = {}
        for b, e, _ in rec:
            f = head(b)
            if f == b or f + self.size.get(self.base + f, -1) == b:   # one piece after the other
                self.size[self.base + f] = e - f

    def read(self, va, n):
        return self.img.read(va - self.base, n).rstrip(b"\xcc")


def symbols(path):
    """our functions: {original address: address in our exe}, and all code addresses, sorted"""
    sym = {}
    rx = re.compile(r"^\s*0001:[0-9a-f]+\s+(\S+)\s+([0-9a-f]{16})\s")
    with open(path, encoding="utf-8", errors="replace") as fh:
        for ln in fh:
            m = rx.match(ln)
            if m:
                sym.setdefault(m.group(1), int(m.group(2), 16))
    out = {int(n[4:], 16): a for n, a in sym.items() if re.fullmatch(r"sub_14[0-9a-f]{7}", n)}
    if os.path.exists(path + ".aliases"):                             # methods of class files keep their C++ name
        with open(path + ".aliases", encoding="utf-8") as fh:
            for r in csv.DictReader(fh):
                if r["symbol"] in sym:
                    out.setdefault(int(r["va"], 16), sym[r["symbol"]])
    return out, sorted(set(sym.values()))


_A = _B = None


def _start(orig, ours, skyre):
    global _A, _B
    _A, _B = Code(orig), Code(ours)
    sys.path.insert(0, os.path.join(skyre, "tools"))


def _score(job):
    va, n, end, ova, on, oend = job
    import asmdiff, codehash
    a, b = _A.read(va, n), _B.read(ova, on)
    if not a or not b:
        return va, "far", 0.0
    if len(a) == len(b) and codehash.masked(va, a, end) == codehash.masked(ova, b, oend):
        return va, "byte-identical", 100.0
    p = min(asmdiff.compare(b, ova, a, va)["instr_eq_pct"], 99.99)    # the same instructions, but a jump goes somewhere else
    return va, "close" if p >= CLOSE else "far", p


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", required=True, help="your SkyrimSE.exe (1.7.104)")
    ap.add_argument("--build", default=os.path.join(ROOT, "out", "boot.exe"), help="our build; its .map must lie next to it")
    ap.add_argument("--skyre", default=os.path.join(ROOT, "skyre"), help="the SkyRE source checkout the build was made from")
    ap.add_argument("--fn", help="show one function: its address in the original, like 140eec1a0")
    ap.add_argument("--csv", help="write one row per function")
    ap.add_argument("--md", help="write the table per area")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) * 3 // 4))
    a = ap.parse_args()
    try:
        import capstone  # noqa: F401
    except ImportError:
        sys.exit("score: needs the disassembler capstone: pip install capstone")
    mp = os.path.splitext(a.build)[0] + ".map"
    units = os.path.join(a.skyre, "units", "units.csv")
    for p in (a.exe, a.build, mp, units):
        if not os.path.exists(p):
            sys.exit("score: %s not found%s" % (p, " (build first: tools/skyre_build.py)" if p in (a.build, mp) else ""))
    t0 = time.time()
    with open(units, encoding="utf-8") as fh:
        U = {int(r["va"], 16): r for r in csv.DictReader(fh)}
    ours, starts = symbols(mp)
    A, B = Code(a.exe), Code(a.build)
    starts = sorted({*starts, *B.size})                               # the map does not name every function of the runtime library

    order = sorted(U)

    def job(va):
        """original address, size, start of the next function; the same three of ours"""
        o = ours[va]
        i, k = bisect.bisect_right(starts, o), bisect.bisect_right(order, va)
        gap = starts[i] - o if i < len(starts) else 0
        return (va, size(va), order[k] if k < len(order) else None, o, B.size.get(o) or gap, o + gap)

    def size(va):
        return A.size.get(va) or int(U[va]["size"] or 0)

    if a.fn:
        va = int(a.fn.lower().replace("sub_", ""), 16)               # 140eec1a0, 0x140eec1a0 or sub_140eec1a0
        if va not in U:
            sys.exit("score: %x is not the start of a function (see units/units.csv)" % va)
        print("%x  %d bytes  %s" % (va, size(va), U[va]["source"] or "no source (%s)" % U[va]["provenance"]))
        if va not in ours:
            sys.exit("score: our build does not contain it")
        import asmdiff
        _, n, _, o, on, _ = job(va)
        r = asmdiff.compare(B.read(o, on), o, A.read(va, n), va)
        _start(a.exe, a.build, a.skyre)
        _, state, p = _score(job(va))
        print("%s: %.1f %% of the instructions are the same (original %d, ours %d)%s\n" % (
            state, int(p * 10) / 10, r["n_theirs"], r["n_ours"], "; the difference is where a jump goes, or how an instruction is encoded" if r["instr_eq_pct"] == 100 and p < 100 else ""))
        print("  %-52s | %s" % ("original", "ours"))
        for x in r["rows"]:
            print("%s %-52s | %s" % (" " if x["match"] else "*", x["theirs"]["text"][:52] if x["theirs"] else "", x["ours"]["text"] if x["ours"] else ""))
        return 0

    rows, jobs = [], []
    for va, u in sorted(U.items()):
        if not u["source"]:
            continue
        if va not in ours:
            rows.append((va, "not in the exe", 0.0))
            continue
        j = job(va)
        if 0 < j[1] <= 0x200000 and 0 < j[4] <= 0x200000:
            jobs.append(j)
        else:
            rows.append((va, "far", 0.0))
    with ProcessPoolExecutor(a.jobs, initializer=_start, initargs=(a.exe, a.build, a.skyre)) as ex:
        for i, r in enumerate(ex.map(_score, jobs, chunksize=256)):
            rows.append(r)
            if i % 20000 == 19999:
                print("  %d of %d" % (i + 1, len(jobs)), flush=True)
    rows.sort()

    import progress
    table = [(state, size(va), U[va]["source"]) for va, state, _ in rows]
    print("\n".join(progress.table(table)))
    if a.csv:
        with open(a.csv, "w", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            w.writerow(["va", "state", "same_instructions_pct", "size", "source"])
            for va, state, p in rows:
                w.writerow(["0x%x" % va, state, p, size(va), U[va]["source"]])
    if a.md:
        with open(a.md, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(progress.table_file(table))
    print("%d functions in %.0f s" % (len(rows), time.time() - t0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
