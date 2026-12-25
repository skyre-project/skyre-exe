#!/usr/bin/env python3
r"""extract.py -- make the game-data part of the build from YOUR copy of SkyrimSE.exe (1.7.104).

The source repo carries no game bytes. The decompiled code still needs the game's initialised data (vtables,
constant tables, strings, the thread-local template) at the addresses it expects. layout/initdata/*.asm.tpl say
WHERE that data lives and how pointers in it map to our symbols; this tool reads the bytes from your exe and writes
the assembler files the build links:

  @DB  <rva> <n>   ->  DB  with n bytes from the exe
  @DD  <rva>       ->  DD  with the 32-bit value from the exe
  @DUP <rva> <n>   ->  DB n DUP(v)  (n equal bytes)

Before anything is written, the bytes the templates read are hashed and compared with layout/fingerprint.json, so
a different game version (or a damaged file) stops here instead of producing a build that crashes later.

  python -I tools/extract.py --exe "<game folder>/SkyrimSE.exe" [--out .local/initdata]

Output stays in .local/ (gitignored): it is derived from the game and must never be committed or shared.
"""
import argparse, glob, hashlib, json, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from pe import Image  # noqa: E402

LAYOUT = os.path.join(ROOT, "layout")
FINGERPRINT = os.path.join(LAYOUT, "fingerprint.json")


def fills(tpl_paths):
    """yield (path, line index, kind, rva, n) for every fill directive"""
    for p in tpl_paths:
        for i, ln in enumerate(open(p, encoding="latin1")):
            if ln.startswith("@"):
                f = ln.split()
                kind, rva = f[0], int(f[1], 16)
                n = 4 if kind == "@DD" else int(f[2])
                yield p, i, kind, rva, n


def fill_hash(img, tpls):
    h = hashlib.sha256()
    count = 0
    for _p, _i, _k, rva, n in fills(tpls):
        h.update(img.read(rva, n))
        count += n
    return h.hexdigest(), count


def expand(img, tpl, out_path):
    out = []
    for ln in open(tpl, encoding="latin1"):
        ln = ln.rstrip("\n")
        if not ln.startswith("@"):
            out.append(ln)
            continue
        f = ln.split()
        kind, rva = f[0], int(f[1], 16)
        if kind == "@DB":
            b = img.read(rva, int(f[2]))
            out.append("  DB " + ",".join("0%02xh" % x for x in b))
        elif kind == "@DD":
            out.append("  DD %d" % struct.unpack("<I", img.read(rva, 4))[0])
        elif kind == "@DUP":
            n = int(f[2])
            b = img.read(rva, n)
            if len(set(b)) != 1:
                raise SystemExit("extract: %s: %d bytes at rva 0x%x are not all equal" % (tpl, n, rva))
            out.append("  DB %d DUP(%d)" % (n, b[0]))
        else:
            raise SystemExit("extract: %s: unknown directive %r" % (tpl, ln[:40]))
    tmp = out_path + ".tmp"
    open(tmp, "w", newline="\n").write("\n".join(out) + "\n")
    os.replace(tmp, out_path)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--exe", required=True, help="your SkyrimSE.exe (1.7.104)")
    ap.add_argument("--out", default=os.path.join(ROOT, ".local", "initdata"))
    ap.add_argument("--write-fingerprint", action="store_true",
                    help="maintainers: record this exe's fill hash as the expected one")
    a = ap.parse_args()
    tpls = sorted(glob.glob(os.path.join(LAYOUT, "initdata", "*.asm.tpl")))
    if not tpls:
        print("extract: no templates under %s" % os.path.join(LAYOUT, "initdata")); return 2
    img = Image(a.exe)
    if img.machine != 0x8664:
        print("extract: %s is not a 64-bit exe" % a.exe); return 2
    whole = hashlib.sha256(img.b).hexdigest()
    got, nbytes = fill_hash(img, tpls)
    if a.write_fingerprint:
        fp = json.load(open(FINGERPRINT)) if os.path.exists(FINGERPRINT) else {"known_exes": {}}
        fp["fill_sha256"], fp["fill_bytes"] = got, nbytes
        fp["known_exes"][whole] = fp["known_exes"].get(whole, "recorded by --write-fingerprint")
        json.dump(fp, open(FINGERPRINT, "w"), indent=1, sort_keys=True)
        print("extract: fingerprint written (%d bytes read)" % nbytes)
    fp = json.load(open(FINGERPRINT))
    if got != fp["fill_sha256"]:
        known = fp.get("known_exes", {}).get(whole)
        print("extract: this exe's data does not match the layout (read %d bytes, hash %s..., expected %s...)."
              % (nbytes, got[:12], fp["fill_sha256"][:12]))
        print("  file sha256 %s %s" % (whole[:16], "(%s)" % known if known else "(unknown build)"))
        print("  SkyRE needs Skyrim Special Edition 1.7.104 (Anniversary Edition update, Steam).")
        return 3
    print("extract: %s ok (%s; %d data bytes match the layout)"
          % (os.path.basename(a.exe), fp.get("known_exes", {}).get(whole, "unrecognised file, matching data"), nbytes))
    os.makedirs(a.out, exist_ok=True)
    for t in tpls:
        expand(img, t, os.path.join(a.out, os.path.basename(t)[:-4]))
    for g in glob.glob(os.path.join(LAYOUT, "glue", "*")):          # byte-free generated glue, copied as is
        dst = os.path.join(a.out, os.path.basename(g))
        data = open(g, "rb").read()
        if not os.path.exists(dst) or open(dst, "rb").read() != data:
            open(dst, "wb").write(data)
    print("extract: wrote %d data files to %s" % (len(tpls), a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
