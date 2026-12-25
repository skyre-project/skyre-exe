#!/usr/bin/env python3
"""where.py -- from an address in a crash report (boot_log.txt) to the function and its source file.

  python tools/where.py boot_log.txt            every line of the log that holds an address, with the function behind it
  python tools/where.py 0x5cb9ed 0x1403         addresses by hand (rva, or full address like 0x1405cb9ed)
  options: --build out/boot.exe (its .map must lie next to it)   --skyre <source checkout>

The addresses belong to ONE build: use the .map of exactly the exe that crashed.
"""
import argparse, bisect, csv, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BASE = 0x140000000


def load(path):
    """[(rva, symbol)] sorted; {C++ name of a class-file method: original address}"""
    rx = re.compile(r"^\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s+f\s")
    with open(path, encoding="utf-8", errors="replace") as fh:
        syms = sorted((int(m.group(2), 16) - BASE, m.group(1)) for m in map(rx.match, fh) if m)
    alias = {}
    if os.path.exists(path + ".aliases"):
        with open(path + ".aliases", encoding="utf-8") as fh:
            alias = {r["symbol"]: int(r["va"], 16) for r in csv.DictReader(fh)}
    return syms, alias


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", nargs="+", help="a log file, or addresses")
    ap.add_argument("--build", default=os.path.join(ROOT, "out", "boot.exe"))
    ap.add_argument("--skyre", default=os.path.join(ROOT, "skyre"))
    a = ap.parse_args()
    mp = os.path.splitext(a.build)[0] + ".map"
    if not os.path.exists(mp):
        sys.exit("where: %s not found (it is made by tools/skyre_build.py together with the exe)" % mp)
    syms, alias = load(mp)
    keys = [s[0] for s in syms]
    units, names = {}, {}
    p = os.path.join(a.skyre, "units", "units.csv")
    if os.path.exists(p):
        with open(p, encoding="utf-8") as fh:
            units = {int(r["va"], 16): r["source"] for r in csv.DictReader(fh)}
    p = os.path.join(a.skyre, "src", "names", "function_names.cpp")
    if os.path.exists(p):
        with open(p, encoding="utf-8") as fh:
            names = {int(m.group(1), 16): m.group(2) for m in re.finditer(r'=sub_(14[0-9a-f]{7})[^"]*"\)  // (.*?)  // ', fh.read())}

    def tell(rva):
        i = bisect.bisect_right(keys, rva) - 1
        if i < 0 or rva - keys[i] > 0x40000:
            return "not in the build's code"
        off, sym = rva - keys[i], syms[i][1]
        m = re.fullmatch(r"sub_(14[0-9a-f]{7})", sym)
        va = int(m.group(1), 16) if m else alias.get(sym)
        if va is None:
            return "%s + 0x%x (host, runtime library or a helper)" % (sym, off)
        c = re.match(r"\?(\w+)@(\w+)@@", sym)
        name = names.get(va) or ("%s::%s" % (c.group(2), c.group(1)) if c else "")
        return "%x%s + 0x%x   %s" % (va, " " + name if name else "", off, units.get(va, ""))

    for w in a.what:
        if os.path.exists(w):
            with open(w, encoding="utf-8", errors="replace") as fh:
                for ln in fh:
                    hits = re.findall(r"\brva 0x([0-9a-f]+)|\bboot(?:\.exe)?\s*\+\s*0x([0-9a-f]+)", ln, re.I)
                    if hits:
                        print(ln.rstrip())
                        for h in hits:
                            r = int(h[0] or h[1], 16)
                            print("    0x%x = %s" % (r, tell(r)))
        elif re.fullmatch(r"(0x)?[0-9a-fA-F]+", w):
            r = int(w, 16)
            print("0x%x = %s" % (r, tell(r - BASE if r >= BASE else r)))
        else:
            sys.exit("where: %s is neither a file nor an address" % w)
    return 0


if __name__ == "__main__":
    sys.exit(main())
