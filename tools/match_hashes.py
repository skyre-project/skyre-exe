#!/usr/bin/env python3
"""match_hashes.py -- make skyre/units/match_hashes.csv from YOUR SkyrimSE.exe: one hash per function of the original,
and skyre/units/tls_offsets.csv from layout/: where each thread-local variable of the source lies.

  python tools/match_hashes.py --exe "<game folder>/SkyrimSE.exe"            write the file
  python tools/match_hashes.py --exe ... --check                              change nothing; exit 1 when it is out of date

skyre's `check.py --match` compares the hashes with the compiled source, so a contributor sees without the game whether a
change makes a function byte-identical, or stops it from being so. The file holds no code: what is hashed, and why very
short functions get the word "small" instead, is explained in skyre/tools/codehash.py.
The original never changes, so this has to run again only when the list of functions (units.csv), the names of
thread-local variables or the hashing changes.

Needs capstone, a disassembler: pip install capstone
"""
import argparse, bisect, csv, os, re, sys, time
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path[:0] = [HERE]
from score import Code  # noqa: E402


_E = _H = None


def _start(exe, tools):
    global _E, _H
    sys.path.insert(0, tools)
    import codehash
    _E, _H = Code(exe), codehash


def _hash(job):
    va, size, limit = job
    return va, _H.original(va, _E.read(va, _E.size.get(va) or size), limit)


def rows_of(units):
    with open(units, encoding="utf-8", newline="") as fh:
        return [r for r in csv.DictReader(fh) if r["provenance"] != "compiler" and r["size"]]


def hashes(exe, skyre, jobs):
    rows = rows_of(os.path.join(skyre, "units", "units.csv"))
    starts = sorted(int(r["va"], 16) for r in rows)
    todo = []
    for r in rows:
        va = int(r["va"], 16)
        i = bisect.bisect_right(starts, va)
        todo.append((va, int(r["size"]), starts[i] if i < len(starts) else None))
    with ProcessPoolExecutor(jobs, initializer=_start, initargs=(exe, os.path.join(skyre, "tools"))) as ex:
        return dict(ex.map(_hash, todo, chunksize=512))


def tls_offsets():
    """{thread-local variable: its offset}, counted through the template of the thread-local block"""
    at, out = 16, {"_Init_thread_epoch": 0x2A08}                      # the block starts with 16 bytes of the runtime library
    with open(os.path.join(ROOT, "layout", "initdata", "tls_template.asm.tpl"), encoding="latin1") as fh:
        for ln in fh:
            f = ln.split()
            if ln.startswith("@"):
                at += 4 if f[0] == "@DD" else int(f[2])
            elif f[:1] == ["DQ"]:
                at += 8
            elif len(f) > 1 and f[1] == "LABEL":
                out[f[0]] = at
                m = re.search(r"\+0x([0-9a-f]+)", ln)
                if m and int(m.group(1), 16) != at:
                    sys.exit("match_hashes: %s lies at %x, but the template says %s" % (f[0], at, m.group(1)))
            elif f[:1] == ["ALIAS"]:
                out[f[1].strip("<>")] = out[f[3].strip("<>")]
    return out


def write(path, text, check):
    """-> is the file out of date (and stays so, with --check)?"""
    old = open(path, encoding="utf-8", newline="").read() if os.path.exists(path) else ""
    same = old.replace("\r\n", "\n") == text
    print("%s %s" % (path, "is up to date" if same else "is out of date" if check else "written"))
    if not same and not check:
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    return check and not same


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", required=True, help="your SkyrimSE.exe (1.7.104)")
    ap.add_argument("--skyre", default=os.path.join(ROOT, "skyre"), help="the SkyRE source checkout")
    ap.add_argument("--check", action="store_true", help="change nothing; exit 1 when the file is out of date")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) * 3 // 4))
    a = ap.parse_args()
    try:
        import capstone  # noqa: F401
    except ImportError:
        sys.exit("match_hashes: needs the disassembler capstone: pip install capstone")
    t0 = time.time()
    H = hashes(a.exe, a.skyre, a.jobs)
    small = sum(h == "small" for h in H.values())
    print("%d functions: %d with a hash, %d too small for one (%.0f s)" % (len(H), len(H) - small, small, time.time() - t0))
    units = os.path.join(a.skyre, "units")
    old = write(os.path.join(units, "match_hashes.csv"), "va,hash\n" + "".join("0x%x,%s\n" % x for x in sorted(H.items())), a.check)
    old |= write(os.path.join(units, "tls_offsets.csv"), "variable,offset\n" + "".join("%s,%x\n" % x for x in sorted(tls_offsets().items())), a.check)
    return 1 if old else 0


if __name__ == "__main__":
    sys.exit(main())
