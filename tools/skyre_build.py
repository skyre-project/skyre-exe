#!/usr/bin/env python3
r"""skyre_build.py -- build a runnable SkyRE game exe from the SkyRE sources and YOUR SkyrimSE.exe.

  python -I tools/skyre_build.py --exe "<game folder>\SkyrimSE.exe" [--skyre ..\skyre] [--target boot]
                                  [--jobs N] [--low-priority]

Steps:
  1. extract   tools/extract.py: check the exe against layout/fingerprint.json, write the game-data assembler files
               to .local/initdata (from the byte-free templates in layout/initdata).
  2. stage     .local/stage/: the tree layout the build core expects, made of directory junctions to the SkyRE
               sources (src/, include/), this repo's host/ and .local/initdata, plus generated files
               (manifest.csv from layout/keep.txt). Nothing is copied; nothing in the sources is changed.
  3. build     tools/core/build.py --targets <target> under the MSVC 14.16 (v141) toolset: compiles every source
               (cached per file in .local/stage/decomp/build), finds what the link still misses and gives it
               stand-ins that report their name when they are called, links. The first run compiles every file, later runs only what changed.
  4. out       out/<target>.exe + out/<target>.map

Everything under .local/ and out/ is derived from the game: never commit or share it.
"""
import argparse, json, os, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOCAL = os.path.join(ROOT, ".local")
STAGE = os.path.join(LOCAL, "stage")
AREAS = ["engine", "game", "shared", "netimmerse", "middleware", "static_init", "unattributed", "generated", "names",
         "unsorted", "samples"]


# ------------------------------------------------------------------------------------------------ toolchain

def glob_1416(inst):
    d = os.path.join(inst, "VC", "Tools", "MSVC")
    return os.path.isdir(d) and any(v.startswith("14.16.") for v in os.listdir(d))


def find_vcvars():
    v = os.environ.get("SKYRE_VCVARS")
    if v and os.path.exists(v):
        return v
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if os.path.exists(vswhere):
        for inst in subprocess.run([vswhere, "-all", "-products", "*", "-property", "installationPath"],
                                   capture_output=True, text=True, timeout=60).stdout.split("\n"):
            cand = os.path.join(inst.strip(), "VC", "Auxiliary", "Build", "vcvars64.bat")
            if inst.strip() and os.path.exists(cand) and glob_1416(inst.strip()):
                return cand
    sys.exit("skyre_build: no Visual C++ toolset 14.16 found. Install \"MSVC v141 - VS 2017 C++ x64/x86 build tools "
             "(v14.16)\" with the Visual Studio installer, or set SKYRE_VCVARS to its vcvars64.bat.")


# ------------------------------------------------------------------------------------------------ staging

def junction(link, target):
    """make (or re-point) a directory junction; never deletes anything but a junction"""
    target = os.path.abspath(target)
    if not os.path.isdir(target):
        sys.exit("skyre_build: missing %s" % target)
    if os.path.lexists(link):
        try:
            cur = os.readlink(link)
        except OSError:
            sys.exit("skyre_build: %s exists and is not a junction; remove it by hand" % link)
        cur = cur[4:] if cur.startswith("\\\\?\\") else cur
        if os.path.normcase(os.path.abspath(cur)) == os.path.normcase(target):
            return
        os.rmdir(link)                     # removes the junction itself, not what it points to
    os.makedirs(os.path.dirname(link), exist_ok=True)
    r = subprocess.run(["cmd", "/c", "mklink", "/J", link, target], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("skyre_build: mklink /J %s failed: %s" % (link, r.stdout + r.stderr))


def write_if_changed(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.exists(path) and open(path, encoding="utf-8").read() == text:
        return
    open(path, "w", encoding="utf-8", newline="\n").write(text)


def stage(skyre):
    dec = os.path.join(STAGE, "decomp")
    src = os.path.join(dec, "src")
    for area in AREAS:
        if os.path.isdir(os.path.join(skyre, "src", area)):
            junction(os.path.join(src, area), os.path.join(skyre, "src", area))
    junction(os.path.join(src, "host"), os.path.join(ROOT, "host"))
    junction(os.path.join(src, "initdata"), os.path.join(LOCAL, "initdata"))
    junction(os.path.join(dec, "include", "shards"), os.path.join(skyre, "include"))
    os.makedirs(os.path.join(src, "stubs"), exist_ok=True)
    core = os.path.join(HERE, "core")
    write_if_changed(os.path.join(dec, "build.py"), open(os.path.join(core, "build.py"), encoding="utf-8").read())
    write_if_changed(os.path.join(src, "entry.cpp"), open(os.path.join(core, "entry.cpp"), encoding="utf-8").read())
    for t in ("resolve_undefined.py", "pe_report.py"):
        write_if_changed(os.path.join(dec, "tools", t), open(os.path.join(core, t), encoding="utf-8").read())
    write_if_changed(os.path.join(STAGE, "tools", "decomp", "fnindex.py"),
                     open(os.path.join(core, "fnindex.py"), encoding="utf-8").read())
    keep = [l.strip() for l in open(os.path.join(ROOT, "layout", "keep.txt")) if l.strip()]
    write_if_changed(os.path.join(dec, "manifest.csv"), "va,source,verdict,instr_pct,byte_pct,notes\n"
                     + "".join("%s,,keep,,,\n" % v for v in keep))
    return dec


def is_link(path):
    try:
        os.readlink(path)                  # junctions and symlinks both answer; plain directories raise
        return True
    except (OSError, ValueError):
        return False


def clean_stage():
    """remove .local/stage: every junction/symlink is removed as a link (os.rmdir / os.unlink) BEFORE anything is
    deleted recursively, so the sources the junctions point to can never be reached"""
    if not os.path.isdir(STAGE):
        print("skyre_build: nothing to clean"); return 0
    links = []
    for dp, dns, _fns in os.walk(STAGE, followlinks=False):
        for d in list(dns):
            p = os.path.join(dp, d)
            if is_link(p):
                links.append(p)
                dns.remove(d)              # never descend into a link
    for p in links:
        os.rmdir(p)
    for dp, dns, _fns in os.walk(STAGE, followlinks=False):
        if any(is_link(os.path.join(dp, d)) for d in dns):
            sys.exit("skyre_build: a link is still present under %s; not deleting" % dp)
    shutil.rmtree(STAGE)
    print("skyre_build: removed %d junction(s) and %s" % (len(links), STAGE))
    return 0


# ------------------------------------------------------------------------------------------------ main

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--exe", help="your SkyrimSE.exe (1.7.104)")
    ap.add_argument("--skyre", default=os.path.join(ROOT, "skyre"), help="the SkyRE source checkout")
    ap.add_argument("--target", default="boot", help="host to build (host/<target>.cpp); default boot = the game")
    ap.add_argument("--jobs", "-j", type=int, metavar="N",
                    help="how many files to compile at once; default: one per CPU thread, at most 16")
    ap.add_argument("--low-priority", action="store_true",
                    help="run the build below normal priority, so other programs come first")
    ap.add_argument("--skip-extract", action="store_true")
    ap.add_argument("--stage-only", action="store_true", help="extract and stage, do not compile")
    ap.add_argument("--clean", action="store_true",
                    help="remove .local/stage safely (junctions first, so nothing they point to is touched) and exit")
    a = ap.parse_args()
    if a.clean:
        return clean_stage()
    if not a.exe:
        ap.error("--exe is needed: the path of your SkyrimSE.exe")
    if a.jobs is not None and a.jobs < 1:
        ap.error("--jobs needs a number of 1 or more")
    skyre = os.path.abspath(a.skyre)
    if not os.path.isdir(os.path.join(skyre, "src")) or not os.path.isdir(os.path.join(skyre, "include")):
        sys.exit("skyre_build: %s is not a SkyRE source checkout (needs src/ and include/)" % skyre)
    exe = os.path.abspath(a.exe)
    t0 = time.time()
    if not a.skip_extract:
        r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "extract.py"), "--exe", exe,
                            "--out", os.path.join(LOCAL, "initdata")])
        if r.returncode:
            return r.returncode
    dec = stage(skyre)
    print("skyre_build: staged %s" % STAGE)
    if a.stage_only:
        return 0
    vcvars = find_vcvars()
    bat = os.path.join(LOCAL, "build_%s.bat" % a.target)
    py = sys.executable
    open(bat, "w", newline="\r\n").write(
        '@echo off\nset SKYRE_EXE=%s\nset SKYRE_JOBS=%s\ncall "%s" -vcvars_ver=14.16 >nul\nif errorlevel 1 exit /b 1\n'
        '"%s" -I "%s" --targets %s\nexit /b %%errorlevel%%\n'
        % (exe, a.jobs or "", vcvars, py, os.path.join(dec, "build.py"), a.target))
    log = os.path.join(LOCAL, "build_%s.log" % a.target)
    print("skyre_build: compiling and linking (log %s) ..." % log)
    with open(log, "w") as fh:
        rc = subprocess.run(["cmd", "/c", bat], stdout=fh, stderr=subprocess.STDOUT,
                            creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS if a.low_priority else 0).returncode
    tail = open(log, errors="replace").read().splitlines()[-12:]
    print("\n".join("  | " + l for l in tail))
    built = os.path.join(dec, "out", a.target + ".exe")
    if rc != 0 or not os.path.exists(built):
        print("skyre_build: BUILD FAILED (rc %d) after %.0f s" % (rc, time.time() - t0))
        return rc or 1
    out = os.path.join(ROOT, "out")
    os.makedirs(out, exist_ok=True)
    shutil.copy2(built, os.path.join(out, a.target + ".exe"))
    mp = os.path.join(dec, "build", a.target + ".map")
    for ext in ("", ".aliases"):           # tools/score.py and tools/where.py read them
        if os.path.exists(mp + ext):
            shutil.copy2(mp + ext, os.path.join(out, a.target + ".map" + ext))
    print("skyre_build: OK -> %s (%.0f s)" % (os.path.join(out, a.target + ".exe"), time.time() - t0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
