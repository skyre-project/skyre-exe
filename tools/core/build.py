#!/usr/bin/env python3
"""build.py -- compiles every source file and links the game executable; the core of tools/skyre_build.py.

tools/skyre_build.py stages the folders this script expects and runs it inside the Visual C++ 2017 environment
(toolset 14.16). To run it by hand, source vcvars64.bat -vcvars_ver=14.16 first.

  1. Checks that `cl` is 19.16.*, the compiler the game was built with.
  2. Compiles all sources with the original's compiler settings as far as known: /O2 /GS- /Gy /Gw. Objects are cached.
  3. Finds what the link still misses and writes stand-ins that report their name when they are called.
  4. Links with the original's image base and options, and compares the shape of the result with the original.
"""
import argparse, time
import concurrent.futures
import functools
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
import threading

ROOT = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(ROOT, "src")
BUILD = os.path.join(ROOT, "build")
OUT = os.path.join(ROOT, "out")
TOOLS = os.path.join(ROOT, "tools")
STUBS_DIR = os.path.join(SRC, "stubs")
CLOSURE_STUBS = os.path.join(STUBS_DIR, "closure_stubs.cpp")
EXE = os.path.join(OUT, "SkyrimSE_decomp.exe")
JOBS = int(os.environ.get("SKYRE_JOBS") or 0) or min(os.cpu_count() or 4, 16)   # compilers at once (skyre_build.py --jobs)
RETAIL = os.environ.get("SKYRE_EXE", "SkyrimSE.exe")   # your game exe (set by the SkyRE build driver)
IMAGE_BASE = "0x140000000"

REPO_ROOT = os.path.dirname(ROOT)

# The original's compiler settings, as far as known:
# /O2 (not /Os: with /O2 alone about twice as many functions come out byte-identical), /GS- , /Gy COMDAT fns, /Gw COMDAT data,
# /MD dynamic CRT (retail links MSVCP140/VCRUNTIME140/api-ms-win-crt-*).
CFLAGS = ["/c", "/nologo", "/FC", "/O2", "/GS-", "/Gy", "/Gw", "/MD",
          "/EHsc", "/std:c++14", "/bigobj"]  # bigobj: the generated stub TU has >65k sections
# Shared headers of the reconstructed tree (the former per-wave *_common.h etc.), found via /I.
INC_SHARED = os.path.join(ROOT, "include", "shards")
CFLAGS.append("/I" + INC_SHARED)

# Link flags reproducing retail's PE shape (see pe_report of retail: image base
# 0x140000000, WINDOWS_GUI, DllCharacteristics 0x8160).
LFLAGS = [
    "/NOLOGO", "/SUBSYSTEM:WINDOWS", "/MACHINE:X64",
    "/BASE:" + IMAGE_BASE, "/FIXED:NO",
    "/DYNAMICBASE", "/HIGHENTROPYVA", "/NXCOMPAT", "/LARGEADDRESSAWARE",
    "/OPT:REF", "/OPT:ICF", "/INCREMENTAL:NO",
]
# Import libraries for the system DLLs the original imports (steam_api64, bink2w64, XINPUT1_3, X3DAudio1_7 and
# d3dx9_42 are third-party / legacy-DirectX and stay stubbed). Without them their __imp_ slots became trap stubs.
LIBS = ["ole32.lib", "kernel32.lib", "user32.lib", "gdi32.lib", "advapi32.lib", "shell32.lib", "ws2_32.lib",
        "crypt32.lib", "winhttp.lib", "setupapi.lib", "hid.lib", "winmm.lib", "d3d11.lib", "dxgi.lib", "dinput8.lib"]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def check_cl():
    r = run(["cl"])
    banner = (r.stderr + r.stdout)
    ver = ""
    for ln in banner.splitlines():
        if "Version" in ln and "Compiler" in ln:
            ver = ln.strip()
            break
    print("  cl: %s" % (ver or "<version banner not found>"))
    if "19.16." not in banner:
        print("  !! WARNING: expected cl 19.16.* (v141 14.16). Toolset mismatch --",
              "source vcvars with -vcvars_ver=14.16 (see build.bat).", file=sys.stderr)
        return False
    return True


# Compile cache stats (obj reuse vs recompile), for the build summary line.
_CACHE = {"hit": 0, "miss": 0}
_RECOMPILED = []          # objects compiled (not cached) in this run: the stub pruner reads their symbols


_INCLUDE_RE = re.compile(r'^[ 	]*#[ 	]*include[ 	]*"([^"]+)"', re.M)


@functools.lru_cache(maxsize=None)
def _header_includes(path):
    """the project headers one file #includes directly (quoted includes resolved in its own dir, then
    decomp/include/shards)"""
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return ()
    out = []
    for inc in _INCLUDE_RE.findall(text):
        for base in (os.path.dirname(path), INC_SHARED):
            h = os.path.normpath(os.path.join(base, inc))
            if os.path.isfile(h):
                out.append(h)
                break
    return tuple(out)


@functools.lru_cache(maxsize=None)
def _header_closure(h):
    """every project header a header pulls in, itself included"""
    seen, todo = {h}, [h]
    while todo:
        for x in _header_includes(todo.pop()):
            if x not in seen:
                seen.add(x)
                todo.append(x)
    return frozenset(seen)


def _dir_headers(src):
    """The project headers src #includes, directly or through other headers (the whole closure: class headers with
    real bases include their base's header, and a chain like PlayerCharacter.h -> Character.h -> Actor.h ->
    TESObjectREFR.h -> TESForm.h is deeper than the two levels followed until 2026-11-24). A TU is recompiled when
    any of them change."""
    out = set()
    for h in _header_includes(src):
        out |= _header_closure(h)
    return sorted(out)


@functools.lru_cache(maxsize=None)
def _headers_in(d):
    # One directory listing per directory, not per TU: with ~70K TUs in dirs of up to ~5K files, globbing per TU
    # spent many minutes listing the same directories before any compile or link started.
    return tuple(sorted(glob.glob(os.path.join(d, "*.h"))))


def _fingerprint(src, flagstr):
    """Content hash of (flags + the .cpp + its sibling headers). The relink uses a
    FIXED flag baseline and agent dirs are immutable once committed, so this is a
    sound cache key; it also invalidates correctly when a file is edited in place
    (e.g. an __RTDynamicCast guard or a dropped function)."""
    h = hashlib.sha1()
    h.update(flagstr.encode())
    for p in [src] + _dir_headers(src):
        try:
            with open(p, "rb") as f:
                h.update(b"\0" + os.path.basename(p).encode() + b"\0")
                h.update(f.read())
        except OSError:
            pass
    return h.hexdigest()


def _obj_path(src):
    # Unique obj name from the path RELATIVE to src/, so same-basename TUs in
    # different agent dirs (e.g. m2/staticinit_reg.cpp and m2b/staticinit_reg.cpp)
    # don't collide on one build/<stem>.obj and silently drop each other.
    try:
        rel = os.path.relpath(src, SRC)
    except ValueError:
        rel = os.path.basename(src)
    stem = os.path.splitext(rel)[0].replace(os.sep, "_").replace("/", "_").replace(".", "_")
    return os.path.join(BUILD, stem + ".obj"), stem


_DIRTY = None
_DIRTY_LOCK = threading.Lock()


def _head_text(src):
    """With DECOMP_BUILD_HEAD=1: the committed text of a .cpp that has uncommitted edits, else None. For trial builds
    while somebody (agents) edits the tree: the build then holds what is committed and no half-written file."""
    global _DIRTY
    if os.environ.get("DECOMP_BUILD_HEAD") != "1":
        return None
    with _DIRTY_LOCK:
        if _DIRTY is None:
            r = subprocess.run(["git", "diff", "--name-only", "HEAD", "--", "src"], cwd=os.path.dirname(SRC), capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError("DECOMP_BUILD_HEAD: git diff failed: " + r.stderr[-300:])
            _DIRTY = {os.path.basename(SRC) + l.split("decomp/src", 1)[1] for l in r.stdout.splitlines() if l.endswith(".cpp")}
            print("    [head] %d files with uncommitted edits are compiled as committed" % len(_DIRTY))
    rel = os.path.basename(SRC) + "/" + os.path.relpath(src, SRC).replace(os.sep, "/")
    if rel not in _DIRTY:
        return None
    r = subprocess.run(["git", "show", "HEAD:decomp/" + rel], cwd=os.path.dirname(SRC), capture_output=True)
    return r.stdout if r.returncode == 0 else None


def _compile_head(src, text, obj, flagstr):
    """compile_one for the committed text; cached by content like the others (no mtime fast path)."""
    h = hashlib.sha1(flagstr.encode() + b"\0head\0" + text)
    for p in _dir_headers(src):
        with open(p, "rb") as f:
            h.update(b"\0" + os.path.basename(p).encode() + b"\0" + f.read())
    fp = h.hexdigest()
    fpfile = obj + ".fp"
    try:
        if os.path.exists(obj) and open(fpfile).read().split("\n")[0].strip() == fp:
            _CACHE["hit"] += 1
            return obj
    except OSError:
        pass
    tmp = obj[:-4] + ".head.cpp"
    with open(tmp, "wb") as f:
        f.write(text)
    r = run(["cl"] + CFLAGS + ["/I" + os.path.dirname(src), "/Fo" + obj, tmp])
    os.remove(tmp)
    if r.returncode != 0:
        sys.stderr.write("COMPILE FAILED (committed text): %s\n%s\n%s\n" % (src, r.stdout, r.stderr))
        return None
    with open(fpfile, "w") as f:
        f.write(fp + "\n")
    _CACHE["miss"] += 1
    _RECOMPILED.append(obj)
    return obj


def compile_one(src):
    """Compile one TU to its unique .obj, reusing a cached .obj when the source +
    sibling headers + flags are unchanged (sidecar <obj>.fp holds the fingerprint).
    Safe to call from a thread pool: each TU writes its own obj / fp / no shared PDB
    (no /Zi in CFLAGS)."""
    obj, stem = _obj_path(src)
    flagstr = " ".join(f for f in CFLAGS if not f.startswith("/I"))  # include paths do not change codegen
    head = _head_text(src)
    if head is not None:
        return _compile_head(src, head, obj, flagstr)
    fpfile = obj + ".fp"
    # Fast path: the .fp sidecar also records (mtime, size) of the .cpp and its sibling headers; when they
    # are unchanged the content hash is not recomputed (hashing ~70K files was most of a no-op build).
    quick = flagstr + "|" + ";".join("%d:%d" % (st.st_mtime_ns, st.st_size)
                                     for st in (os.stat(p) for p in [src] + _dir_headers(src)))
    old = None
    if os.path.exists(obj) and os.path.exists(fpfile):
        try:
            old = open(fpfile).read().split("\n")
        except OSError:
            old = None
        if old and len(old) > 1 and old[1] == quick:
            _CACHE["hit"] += 1
            return obj
    fp = _fingerprint(src, flagstr)
    if old and old[0].strip() == fp:
        try:
            open(fpfile, "w").write(fp + "\n" + quick)
        except OSError:
            pass
        _CACHE["hit"] += 1
        return obj
    r = run(["cl"] + CFLAGS + ["/Fo" + obj, src])
    for wait in (5, 20, 60):          # cl ended without a message: memory or processes ran short for a moment, not the source
        if r.returncode == 0 or re.search(r"error [A-Z]+\d+", r.stdout + r.stderr):
            break
        time.sleep(wait)
        r = run(["cl"] + CFLAGS + ["/Fo" + obj, src])
    if r.returncode != 0:
        sys.stderr.write("COMPILE FAILED: %s\n%s\n%s\n" % (src, r.stdout, r.stderr))
        return None
    for ln in (r.stdout + r.stderr).splitlines():
        if "warning" in ln.lower():
            print("    [warn] %s: %s" % (stem, ln.strip()))
    try:
        open(fpfile, "w").write(fp + "\n" + quick)
    except OSError:
        pass
    _CACHE["miss"] += 1
    _RECOMPILED.append(obj)
    return obj


DATA_DIR = os.path.join(SRC, "initdata")


def crt_thread_statics_obj():
    """Extract the CRT member that defines the thread-safe-statics TLS epoch (_Init_thread_epoch) from
    msvcrt.lib into build/ (build-time only, never committed), so it can be linked right after the
    retail-shaped TLS template. Returns its path, or None if it cannot be found."""
    out = os.path.join(BUILD, "crt_thread_safe_statics.obj")
    if os.path.exists(out):
        return out
    for d in os.environ.get("LIB", "").split(";"):
        lib = os.path.join(d, "msvcrt.lib")
        if not d or not os.path.exists(lib):
            continue
        r = run(["lib", "/nologo", "/list", lib])
        member = next((l.strip() for l in r.stdout.splitlines() if l.strip().endswith("thread_safe_statics.obj")), None)
        if member and run(["lib", "/nologo", "/extract:" + member, "/out:" + out, lib]).returncode == 0:
            return out
    sys.stderr.write("warning: thread_safe_statics.obj not found in msvcrt.lib; TLS +0x2a08 epoch not placed\n")
    return None


def assemble_data():
    """Assemble the generated initialised-data sources (src/initdata/*.asm, from
    tools/decomp/gen_data.py -- sharded by retail address) with ml64, in parallel. Each shard is cached on its
    content hash, so a regeneration only re-assembles the shards it changed."""
    import hashlib

    def one(asm):
        obj = os.path.join(BUILD, "data_" + os.path.splitext(os.path.basename(asm))[0] + ".obj")
        h = hashlib.sha1(open(asm, "rb").read()).hexdigest()
        fpfile = obj + ".fp"
        if os.path.exists(obj) and os.path.exists(fpfile) and open(fpfile).read().strip() == h:
            return obj, False
        r = run(["ml64", "/nologo", "/c", "/Fo" + obj, asm])
        if r.returncode != 0:
            sys.stderr.write("ASSEMBLE FAILED: %s\n%s\n%s\n" % (asm, r.stdout[-3000:], r.stderr))
            return None, True
        open(fpfile, "w").write(h)
        return obj, True

    asms = sorted(glob.glob(os.path.join(DATA_DIR, "*.asm")))
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as ex:
        res = list(ex.map(one, asms))
    if any(o is None for o, _ in res):
        return None
    n = sum(1 for _, built in res if built)
    if n:
        print("  assembled %d of %d data shards" % (n, len(res)))
    return [o for o, _ in res]


def compile_many(sources):
    """Compile sources in parallel (thread pool -> concurrent cl processes), reusing
    cached objs. Returns (objs, ok). Order is not significant for linking."""
    objs = []
    ok = True
    # Fast no-change path, single-threaded on purpose (16 threads stat-ing 70K files is SLOWER than one):
    # timestamps/sizes come from one os.scandir per directory (free on Windows), and the per-object quick keys
    # live in one index file instead of 70K .fp sidecars. Anything not provably unchanged goes to the pool.
    flagstr = " ".join(f for f in CFLAGS if not f.startswith("/I"))  # include paths do not change codegen
    idx_path = os.path.join(BUILD, "_quick_index.json")
    try:
        index = json.load(open(idx_path))
    except (OSError, ValueError):
        index = {}
    stat_cache = {}

    def dir_stats(d):
        if d not in stat_cache:
            m = {}
            try:
                for e in os.scandir(d):
                    if e.is_file():
                        st = e.stat()
                        m[e.path] = "%d:%d" % (st.st_mtime_ns, st.st_size)
            except OSError:
                pass
            stat_cache[d] = m
        return stat_cache[d]
    built = dir_stats(BUILD)
    todo = []
    for s in sources:
        obj = _obj_path(s)[0]
        d = os.path.dirname(s)
        st = dir_stats(d)
        ent = index.get(obj)
        if isinstance(ent, dict) and obj in built:
            key = flagstr + "|" + ";".join(dir_stats(os.path.dirname(p)).get(p, "?") for p in [s] + ent["d"])
            if ent["k"] == key:
                _CACHE["hit"] += 1
                objs.append(obj)
                continue
        todo.append((s, obj, None))
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as ex:
        for (s, obj, _), o in zip(todo, ex.map(compile_one, [t[0] for t in todo])):
            if o is None:
                ok = False
            else:
                objs.append(o)
                deps = _dir_headers(s)
                index[obj] = {"k": flagstr + "|" + ";".join(dir_stats(os.path.dirname(p)).get(p, "?")
                                                            for p in [s] + deps), "d": deps}
    try:
        json.dump(index, open(idx_path + ".tmp", "w"))
        os.replace(idx_path + ".tmp", idx_path)
    except OSError:
        pass
    return objs, ok


# Third-party DLLs retail imports that ship in the GAME folder (no SDK import lib): exports retail imports by name.
# build.py generates an import lib per DLL from these lists (lib /def, build-time only, never committed) and links
# them DELAY-LOADED, so an image only needs the DLL when such a function is actually called (hosts that never call
# Steam/Bink still start outside the game folder; a host run from the game folder finds them via the current dir).
GAME_DLL_EXPORTS = {
    "steam_api64": ["SteamAPI_RegisterCallback", "SteamAPI_RegisterCallResult", "SteamAPI_Init",
                    "SteamInternal_CreateInterface", "SteamAPI_RunCallbacks", "SteamAPI_UnregisterCallResult",
                    "SteamAPI_UnregisterCallback", "SteamInternal_ContextInit",
                    "SteamInternal_FindOrCreateUserInterface", "SteamAPI_GetHSteamUser"],
    "bink2w64": ["BinkPause", "BinkSetSoundSystem", "BinkCopyToBufferRect", "BinkClose", "BinkWait", "BinkNextFrame",
                 "BinkDoFrame", "BinkOpen", "BinkOpenDirectSound"],
    # DirectX June 2010 redistributable DLLs (installed in System32 by the DirectX runtime, no import lib in the
    # Windows SDK): retail imports these by name too
    "X3DAudio1_7": ["X3DAudioCalculate", "X3DAudioInitialize"],
    "d3dx9_42": ["D3DXMatrixInverse", "D3DXVec3TransformCoord", "D3DXMatrixMultiplyTranspose", "D3DXVec3TransformNormal",
                 "D3DXVec3Normalize", "D3DXPlaneTransform", "D3DXPlaneNormalize", "D3DXMatrixMultiply",
                 "D3DXMatrixTranspose"],
}
_GAME_LIBS = []


def game_dll_libs():
    """[import libs..., delayimp.lib, /DELAYLOAD:<dll>...] for GAME_DLL_EXPORTS (generated once into build/)."""
    if _GAME_LIBS:
        return _GAME_LIBS
    out = []
    for dll, names in sorted(GAME_DLL_EXPORTS.items()):
        lib = os.path.join(BUILD, dll + ".lib")
        dfn = os.path.join(BUILD, dll + ".def")
        text = "LIBRARY %s.dll\nEXPORTS\n" % dll + "".join("    %s\n" % n for n in names)
        if not (os.path.exists(lib) and os.path.exists(dfn) and open(dfn).read() == text):
            open(dfn, "w").write(text)
            r = run(["lib", "/NOLOGO", "/MACHINE:X64", "/DEF:" + dfn, "/OUT:" + lib])
            if r.returncode != 0:
                sys.stderr.write("warning: import lib for %s.dll failed: %s\n" % (dll, r.stdout + r.stderr))
                continue
        out += [lib, "/DELAYLOAD:%s.dll" % dll]
    if out:
        out.append("delayimp.lib")
    _GAME_LIBS.extend(out)
    return _GAME_LIBS


def link(objs, log_path, extra=None, exe=None, lflags=None, rsp=None):
    # Route everything through a response file: with ~1000+ object files (and a
    # per-function /INCLUDE keep-list) the direct command line blows the Windows
    # 32 KB limit (WinError 206). exe/lflags/rsp let several targets link concurrently.
    args = objs + LIBS + game_dll_libs() + (lflags or LFLAGS) + (extra or []) + ["/OUT:" + (exe or EXE)]
    rsp = rsp or os.path.join(BUILD, "link.rsp")
    with open(rsp, "w") as f:
        for tok in args:
            f.write(('"%s"' % tok if " " in tok else tok) + "\n")
    import time as _t
    t0 = _t.time()
    r = run(["link", "@" + rsp])
    print("    link.exe %s: %d objects, %.0fs" % (os.path.basename(exe or EXE), len(objs), _t.time() - t0))
    with open(log_path, "w") as f:
        f.write("link @%s\n\n%s\n\n%s" % (rsp, "\n".join(args), r.stdout + r.stderr))
    return r.returncode, r.stdout + r.stderr


def matched_symbols():
    """Derive the keep-list of reconstructed-function symbols from the manifests.

    Every matched target is defined `extern "C" void sub_<lowhexva>()` (the TU
    filename and the template macros both follow that), so the exact linker
    symbol is `sub_%x` of the function's VA. Reading the `va` column of
    decomp/manifest.csv + manifest.d/*.csv gives the whole set without parsing
    objs."""
    import csv, glob as _glob
    syms = set()
    paths = [os.path.join(ROOT, "manifest.csv")]
    paths += sorted(_glob.glob(os.path.join(ROOT, "manifest.d", "*.csv")))
    for p in paths:
        if not os.path.exists(p):
            continue
        try:
            rows = list(csv.DictReader(open(p, newline="")))
        except Exception:
            continue
        for row in rows:
            v = (row.get("va") or "").strip()
            if not v:
                continue
            try:
                n = int(v, 16) if v.lower().startswith("0x") else int(v)
            except ValueError:
                continue
            syms.add("sub_%x" % n)
    return syms


def symbols_in_map(map_path, wanted):
    """Count how many `wanted` symbols the linker MAP lists as present."""
    if not os.path.exists(map_path):
        return 0
    toks = set()
    with open(map_path, "r", errors="replace") as f:
        for ln in f:
            toks.update(ln.split())
    return len(wanted & toks)


def icf_folded(map_path, wanted):
    """How many `wanted` symbols /OPT:ICF folded onto an address shared with
    another wanted symbol. The MAP still lists every folded symbol (so presence
    counts them), but they are aliases of one body -- e.g. the ~1.7k identical
    `ret 0` tiny functions. Retail did not fold them; reported for visibility."""
    if not os.path.exists(map_path):
        return 0
    at = {}
    with open(map_path, "r", errors="replace") as f:
        for ln in f:
            p = ln.split()
            if len(p) >= 3 and p[1] in wanted:
                at.setdefault(p[2], set()).add(p[1])
    return sum(len(s) - 1 for s in at.values() if len(s) > 1)


def _tracked_cpp():
    """Set of absolute paths of git-tracked .cpp under src/ (None if git fails)."""
    r = run(["git", "-C", ROOT, "ls-files", "src"])
    if r.returncode != 0:
        return None
    out = r.stdout if isinstance(r.stdout, str) else ""
    return set(os.path.normpath(os.path.join(ROOT, p.strip()))
               for p in out.splitlines() if p.strip().endswith(".cpp"))


def collect_sources(committed_only=False):
    """entry.cpp + every reconstructed TU: src/samples/*.cpp plus every
    src/<agent>/**/*.cpp the matching swarm produced. Excludes the stub
    machinery (src/stubs/, added separately) and per-agent _w/ scratch dirs and
    *.cpp.in templates. With committed_only, agent TUs are restricted to
    git-tracked files -- so a validating relink ignores in-flight subagents'
    not-yet-committed (half-written) dirs instead of false-failing on them."""
    srcs = [os.path.join(SRC, "entry.cpp")]
    samples = sorted(glob.glob(os.path.join(SRC, "samples", "*.cpp")))
    tracked = _tracked_cpp() if committed_only else None
    agent = []
    for p in glob.glob(os.path.join(SRC, "**", "*.cpp"), recursive=True):
        rel = os.path.relpath(p, SRC).replace("\\", "/")
        top = rel.split("/")[0]
        if rel == "entry.cpp" or top in ("samples", "stubs", "host"):
            continue
        if "/_w/" in "/" + rel:                      # per-agent scratch/template dir
            continue
        if tracked is not None and os.path.normpath(p) not in tracked:
            continue                                 # uncommitted (in-flight) TU
        agent.append(p)
    # BUILD_EXCLUDE=<path>[;<path>...] (relative to src/): leave out half-written / broken TUs of in-flight agents
    excl = set(os.path.normpath(os.path.join(SRC, e.strip())) for e in os.environ.get("BUILD_EXCLUDE", "").split(";")
               if e.strip())
    agent = sorted(set(a for a in agent if os.path.normpath(a) not in excl))
    return srcs + samples + agent, len(samples), len(agent)


STUB_DEF_RE = re.compile(r"^(?:long long (\S+)\(void\) \{|unsigned char (\S+)\[16\] = \{0\};)")


def _fnindex():
    """tools/decomp/fnindex.py (class files: /alternatename sub_<va>=<method> directives, map normalisation)"""
    p = os.path.join(REPO_ROOT, "tools", "decomp")
    if p not in sys.path:
        sys.path.insert(0, p)
    import fnindex
    return fnindex


def class_aliases(sources, obj_of):
    """{decorated method name: "sub_<va>"} over the objects of class files (every source not named sub_<va>.cpp;
    docs/decomp/class-files.md)"""
    objs = []
    for s in sources:
        if s in obj_of and not os.path.basename(s).startswith("sub_") and os.path.exists(obj_of[s]):
            try:
                if "SKD_FN(" in open(s, encoding="utf-8", errors="replace").read():
                    objs.append(obj_of[s])     # other sources use /alternatename for imports / CRT: not ours
            except OSError:
                pass
    return _fnindex().map_aliases(objs)


def normalize_map(mapf, aliases):
    """a class-file method is listed under its decorated name: rewrite it to sub_<va> so every map reader keeps
    finding functions by address name (BOOT_* options, calltrace, rva2sym, audits)"""
    if aliases and os.path.exists(mapf):
        n = _fnindex().normalize_map(mapf, aliases)
        if n:
            print("    map %s: %d class method(s) listed as sub_<va>" % (os.path.basename(mapf), n))


CLASS_ALIASES = {}


def defined_externals(objs):
    """external symbols the given objects DEFINE (dumpbin /symbols: SECTn ... External | name), in parallel; a class
    file's /alternatename sub_<va>=<method> directives count as defining sub_<va>"""
    def one(o):
        r = run(["dumpbin", "/nologo", "/symbols", o])
        out = {ln.rsplit("|", 1)[1].strip() for ln in r.stdout.splitlines()
               if " External " in ln and " SECT" in ln and "|" in ln}
        try:
            out |= {"sub_%x" % va for va in _fnindex().obj_aliases(o)}
        except Exception:
            pass
        return out
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as ex:
        return set().union(*ex.map(one, objs)) if objs else set()


def prune_stubs(defined, paths=None):
    """drop the stubs of now-defined symbols from every generated stub file (strong stubs would collide with the
    new definitions: LNK2005); returns the stub sources that changed"""
    changed = []
    for path in (paths if paths is not None else glob.glob(os.path.join(STUBS_DIR, "*.cpp"))):
        if not os.path.exists(path):
            continue
        lines = open(path, encoding="utf-8", errors="replace").read().split("\n")
        keep = []
        for ln in lines:
            m = STUB_DEF_RE.match(ln)
            if m and (m.group(1) or m.group(2)) in defined:
                continue
            keep.append(ln)
        if len(keep) != len(lines):
            open(path, "w", encoding="utf-8", newline="\n").write("\n".join(keep))
            changed.append(path)
    return changed


def build_targets(a):
    """--targets: compile once, one probe link for the stub set, then link every target concurrently."""
    import time as _t
    hosts_all = sorted(os.path.splitext(os.path.basename(p))[0] for p in glob.glob(os.path.join(SRC, "host", "*.cpp")))
    want = [t.strip() for t in a.targets.split(",") if t.strip()]
    if want == ["all"]:
        want = ["shell"] + hosts_all
    bad = [t for t in want if t != "shell" and t not in hosts_all]
    if bad:
        sys.stderr.write("--targets: unknown host(s) %s (have: %s)\n" % (bad, ", ".join(hosts_all)))
        return 2
    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(STUBS_DIR, exist_ok=True)
    print("== multi-target build: %s ==" % ", ".join(want))
    check_cl()
    t_all = _t.time()
    sources, n_samples, n_agent = collect_sources(committed_only=a.committed_only)
    entry = os.path.join(SRC, "entry.cpp")
    common = [s for s in sources if s != entry]
    host_srcs = {h: os.path.join(SRC, "host", h + ".cpp") for h in want if h != "shell"}
    t0 = _t.time()
    objs, ok = compile_many(common + [entry] + list(host_srcs.values()))
    print("  compiled %d, cached %d (%d TUs), %.0fs" % (_CACHE["miss"], _CACHE["hit"], len(objs), _t.time() - t0))
    if not ok:
        return 2
    obj_of = {s: _obj_path(s)[0] for s in common + [entry] + list(host_srcs.values())}
    data_objs = assemble_data()
    if data_objs is None:
        return 2
    tls = [o for o in data_objs if os.path.basename(o) == "data_tls_template.obj"]
    tss = crt_thread_statics_obj() if tls else None
    head = tls + ([tss] if tss else [])
    tail = [o for o in data_objs if o not in tls]
    common_objs = [obj_of[s] for s in common]
    keep = matched_symbols()
    CLASS_ALIASES.clear()
    CLASS_ALIASES.update(class_aliases(common, obj_of))

    def cfg(t):
        if t == "shell":
            mapf = os.path.join(BUILD, "shell.map")
            return dict(name=t, exe=os.path.join(OUT, "SkyrimSE_decomp.exe"), main=obj_of[entry], trap=False,
                        lflags=list(LFLAGS), mapf=mapf,
                        extra=["/INCLUDE:" + s for s in sorted(keep)] + ["/MAP:" + mapf])
        lf = list(LFLAGS)
        lf[lf.index("/SUBSYSTEM:WINDOWS")] = "/SUBSYSTEM:CONSOLE"
        if not os.environ.get("BUILD_ICF"):
            # identical-COMDAT folding is 14 s of a 26 s host link and hosts do not need it to run (the shell keeps
            # it for the retail-shaped image); BUILD_ICF=1 folds host images too
            lf[lf.index("/OPT:ICF")] = "/OPT:NOICF"
        mapf = os.path.join(BUILD, t + ".map")
        return dict(name=t, exe=os.path.join(OUT, t + ".exe"), main=obj_of[host_srcs[t]], trap=True, lflags=lf,
                    mapf=mapf, extra=["/MAP:" + mapf])

    # One probe link (the shell configuration, no stubs) yields every unresolved RE symbol the common objects
    # need; the shared stub files are generated once from it (plain for the shell, trapping for hosts).
    t0 = _t.time()
    probe = cfg("shell")
    plog = os.path.join(BUILD, "probe.log")
    # Skip the probe when its inputs are unchanged since the last one: same object set, nothing recompiled,
    # same generated data objects -- the previous stub objects are then still exactly right.
    import hashlib as _h
    sig = _h.sha1(("\n".join(sorted(common_objs + head + tail + [obj_of[entry]])) + "\n" + "\n".join(
        "%s:%d" % (o, os.stat(o).st_mtime_ns) for o in head + tail)).encode()).hexdigest()
    sig_path = os.path.join(BUILD, "_probe.sig")
    trap_path = os.path.join(STUBS_DIR, "host_trap_stubs.cpp")
    stub_obj = {}
    have_stubs = all(os.path.exists(_obj_path(p)[0]) for p in (CLOSURE_STUBS, trap_path))
    if _CACHE["miss"] == 0 and os.path.exists(sig_path) and open(sig_path).read() == sig and have_stubs:
        stub_obj = {False: _obj_path(CLOSURE_STUBS)[0], True: _obj_path(trap_path)[0]}
        print("  probe skipped (inputs unchanged): reusing the stub objects")
        return _link_all(want, cfg, head, common_objs, tail, stub_obj, keep, t_all)
    if have_stubs and len(_RECOMPILED) <= 400 and not os.environ.get("BUILD_PROBE"):
        # Fast path (no probe link): drop the stubs the recompiled objects now define, recompile only the stub
        # files that changed, and link straight away. A link that still reports unresolved / duplicate symbols
        # falls back to the probe below. BUILD_PROBE=1 forces the probe.
        t1 = _t.time()
        pruned = prune_stubs(defined_externals(list(_RECOMPILED)))
        if all(compile_one(p) for p in pruned):
            print("  fast path: %d stub file(s) pruned, %.0fs" % (len(pruned), _t.time() - t1))
            stub_obj = {False: _obj_path(CLOSURE_STUBS)[0], True: _obj_path(trap_path)[0]}
            rc = _link_all(want, cfg, head, common_objs, tail, stub_obj, keep, t_all, optimistic=True)
            if rc != "probe":
                if rc == 0:
                    open(sig_path, "w").write(sig)
                return rc
            print("  fast path: unresolved/duplicate symbols -- running the probe link")
    plf = [f if f != "/OPT:ICF" else "/OPT:NOICF" for f in probe["lflags"]]   # the probe only needs symbol resolution
    rc, out = link(head + [probe["main"]] + common_objs + tail, plog, probe["extra"], exe=os.path.join(BUILD, "probe.exe"),
                   lflags=plf, rsp=os.path.join(BUILD, "probe.rsp"))
    for trap, path in ((False, CLOSURE_STUBS), (True, trap_path)):
        if rc != 0 and "unresolved external" in out:
            g = run([sys.executable, os.path.join(TOOLS, "resolve_undefined.py"), plog, "--out", path]
                    + (["--trap"] if trap else []))
            if g.returncode != 0:
                sys.stderr.write(g.stdout + g.stderr)
    # Never stub a name a class file aliases (/alternatename sub_<va>=<method>): a strong stub wins over the alias in
    # the final link, so the method would silently never run (2026-11-23: the probe reported 2 aliased constructors
    # unresolved and boot hit their stubs). Without the stub a real resolution failure shows as a link error instead.
    shadow = prune_stubs(set(CLASS_ALIASES.values()))
    if shadow:
        print("  probe: dropped stubs of class-file aliases in %d stub file(s)" % len(shadow))
    for trap, path in ((False, CLOSURE_STUBS), (True, trap_path)):
        if os.path.exists(path):
            o = compile_one(path)
            if o is None:
                return 2
            stub_obj[trap] = o
    print("  probe link + stubs: %.0fs" % (_t.time() - t0))
    if len(stub_obj) == 2:
        open(sig_path, "w").write(sig)
    return _link_all(want, cfg, head, common_objs, tail, stub_obj, keep, t_all)


def _declare_stub_hit(path):
    """A host's private trapping-stub file is linked TOGETHER with the shared host_trap_stubs.obj, which already
    defines __stub_hit: turn the generated definition into a declaration (else LNK2005 __stub_hit)."""
    if not os.path.exists(path):
        return
    src = open(path, encoding="utf-8", errors="replace").read()
    i = src.find('extern "C" __declspec(noinline) void __stub_hit(')
    if i < 0:
        return
    j = src.find("\n}\n", i)
    if j < 0:
        return
    src = src[:i] + 'extern "C" void __stub_hit(const char* name, void* ret);   // defined in host_trap_stubs.cpp' + src[j + 2:]
    src = src.replace('extern "C" volatile int __stub_hit_exits = 1;',
                      'extern "C" volatile int __stub_hit_exits;   // defined in host_trap_stubs.cpp')
    open(path, "w", encoding="utf-8", newline="\n").write(src)


def _link_all(want, cfg, head, common_objs, tail, stub_obj, keep, t_all, optimistic=False):
    """link every target concurrently; optimistic: return "probe" when a link failed on symbols a regenerated stub
    set would fix (unresolved / duplicate), instead of reporting the failure"""
    import time as _t

    def one(t):
        c = cfg(t)
        log = os.path.join(BUILD, "link_%s.log" % t)
        objs_t = head + [c["main"]] + common_objs + tail + ([stub_obj[c["trap"]]] if c["trap"] in stub_obj else [])
        rsp = os.path.join(BUILD, "link_%s.rsp" % t)
        rc, out = link(objs_t, log, c["extra"], exe=c["exe"], lflags=c["lflags"], rsp=rsp)
        if rc != 0 and "unresolved external" in out and c["trap"]:
            # host-only references: a private trapping stub set for this host, then relink
            hs = os.path.join(STUBS_DIR, "host_%s_stubs.cpp" % t)
            run([sys.executable, os.path.join(TOOLS, "resolve_undefined.py"), log, "--out", hs, "--trap"])
            prune_stubs(set(CLASS_ALIASES.values()), [hs])     # never stub a class-file alias (see build_targets)
            if os.path.exists(hs) and not re.search(r"PHASE1-STUB|__stub_hit\(\"|/alternatename:",
                                                    open(hs, encoding="utf-8", errors="replace").read()):
                os.remove(hs)     # nothing left to stub: the link error is real (e.g. an alias that did not resolve)
            _declare_stub_hit(hs)
            o = compile_one(hs) if os.path.exists(hs) else None
            if o:
                rc, out = link(objs_t + [o], log, c["extra"], exe=c["exe"], lflags=c["lflags"], rsp=rsp)
        msg = "LINK OK" if rc == 0 else "LINK FAILED (see %s)" % log
        if rc == 0:
            normalize_map(c["mapf"], CLASS_ALIASES)
        if rc == 0 and t == "shell":
            msg += ", image presence %d/%d" % (symbols_in_map(c["mapf"], keep), len(keep))
        symbolic = rc != 0 and re.search(r"LNK2019|LNK2001|LNK2005|LNK1120|LNK1169", out) is not None
        return t, rc, msg, symbolic

    t0 = _t.time()
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(len(want), 8)) as ex:
        res = list(ex.map(one, want))
    print("  parallel links: %.0fs" % (_t.time() - t0))
    if optimistic and any(sym for _, _, _, sym in res):
        return "probe"
    res = [r[:3] for r in res]
    for t, rc, msg in res:
        print("  [%s] %-12s %s" % ("OK " if rc == 0 else "ERR", t, msg))
    print("  total %.0fs" % (_t.time() - t_all))
    return 0 if all(rc == 0 for _, rc, _ in res) else 3


def main():
    ap = argparse.ArgumentParser(description="Phase-1 linkable-shell build")
    ap.add_argument("--full", action="store_true",
                    help="also compile+link the full stub set (src/stubs/all_stubs_*.cpp, "
                         "generate first with gen_stubs.py --emit-stubs) with /OPT:NOREF "
                         "so ALL ~93,770 functions stay in the image -- the full-image shell")
    ap.add_argument("--committed-only", action="store_true",
                    help="restrict reconstructed TUs to git-tracked files, so a relink "
                         "run while subagents are still writing ignores their uncommitted dirs")
    ap.add_argument("--check-dirs", nargs="+", metavar="DIR",
                    help="FAST per-batch gate: compile-only the given src/<dir> agent dirs "
                         "under the full /EHsc baseline (NO link), using the obj cache. Catches "
                         "the per-TU compile breakages (__RTDynamicCast C2382, undeclared ids) "
                         "that a committed-only relink would otherwise take minutes to surface. "
                         "Exits 0 if all compile, 2 (naming the failing TUs) otherwise.")
    ap.add_argument("--host", metavar="NAME",
                    help="RUNNABLE host build: link src/host/NAME.cpp (instead of entry.cpp) "
                         "with every reconstructed TU + initialised data into a CONSOLE exe "
                         "out/NAME.exe; missing functions become TRAPPING stubs that print "
                         "'STUB HIT <name> (called from rva ..)' and exit(3)")
    ap.add_argument("--targets", metavar="LIST",
                    help="build several images in ONE pass: comma list of 'shell' and/or host names (or 'all' = "
                         "shell + every src/host/*.cpp). Compiles once, finds the missing-function stubs with one "
                         "probe link, then links every target in parallel (per-target rsp/log/map: "
                         "build/<target>.map). Prints one line per target.")
    a = ap.parse_args()
    if a.targets:
        return build_targets(a)

    global EXE, CLOSURE_STUBS
    trap = []
    if a.host:
        host_src = os.path.join(SRC, "host", a.host + ".cpp")
        if not os.path.exists(host_src):
            sys.stderr.write("--host: %s not found\n" % host_src)
            return 2
        EXE = os.path.join(OUT, a.host + ".exe")
        CLOSURE_STUBS = os.path.join(STUBS_DIR, "host_%s_stubs.cpp" % a.host)
        LFLAGS[LFLAGS.index("/SUBSYSTEM:WINDOWS")] = "/SUBSYSTEM:CONSOLE"
        trap = ["--trap"]

    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(STUBS_DIR, exist_ok=True)

    print("== Phase-1 shell build%s ==" % (" (FULL image)" if a.full else " (sample closure)"))
    check_cl()

    if a.check_dirs:
        files = []
        for d in a.check_dirs:
            files += glob.glob(os.path.join(SRC, d, "**", "*.cpp"), recursive=True)
        files = sorted(set(files))
        if not files:
            sys.stderr.write("--check-dirs: no .cpp found under %s\n" % a.check_dirs)
            return 2
        print("  compile-check %d TUs in %s (/EHsc baseline, no link) ..."
              % (len(files), ", ".join(a.check_dirs)))
        objs, ok = compile_many(files)
        print("    compiled %d, cached %d" % (_CACHE["miss"], _CACHE["hit"]))
        if not ok:
            got = {o for o in objs}
            bad = [s for s in files if _obj_path(s)[0] not in got]
            sys.stderr.write("  COMPILE-CHECK FAILED (%d TU(s)):\n    %s\n"
                             % (len(bad), "\n    ".join(bad)))
            return 2
        print("  COMPILE-CHECK OK: %d/%d TUs compile under /EHsc" % (len(files), len(files)))
        return 0

    sources, n_samples, n_agent = collect_sources(committed_only=a.committed_only)
    if a.host:
        sources = [host_src] + [x for x in sources if os.path.basename(x) != "entry.cpp"]
    extra_link = []
    if a.full:
        full_stubs = sorted(glob.glob(os.path.join(STUBS_DIR, "all_stubs_*.cpp")))
        if not full_stubs:
            sys.stderr.write("--full needs the stub set; run:\n"
                             "  python -I decomp/tools/gen_stubs.py --emit-stubs decomp/src/stubs\n")
            return 2
        sources += full_stubs
        # keep every stub in the image (don't /OPT:REF-strip the unreferenced 93k).
        extra_link = ["/OPT:NOREF", "/OPT:NOICF"]
    print("  compiling %d TUs (entry + %d samples + %d reconstructed%s) ..."
          % (len(sources), n_samples, n_agent,
             " + %d stub chunks" % len(full_stubs) if a.full else ""))
    import time as _t
    _t0 = _t.time()
    objs, ok = compile_many(sources)
    print("    compiled %d, cached %d (parallel obj cache), %.0fs" % (_CACHE["miss"], _CACHE["hit"], _t.time() - _t0))
    if not ok:
        return 2
    _t0 = _t.time()
    data_objs = assemble_data()
    print("    initdata assembled in %.0fs" % (_t.time() - _t0))
    if data_objs is None:
        return 2
    if data_objs:
        print("  + initialised data: %d generated .asm (src/initdata, ml64)" % len(data_objs))
        # The retail-shaped TLS template must be the FIRST .tls$ contribution (right after the
        # CRT's _tls_start) so its labels land on retail TLS offsets: link it first.
        tls = [o for o in data_objs if os.path.basename(o) == "data_tls_template.obj"]
        # The template ends at retail's +0x2a08, where retail has the CRT's _Init_thread_epoch (code reads
        # it there raw). Link the CRT's own thread_safe_statics.obj right after it so the epoch lands there.
        tss = crt_thread_statics_obj() if tls else None
        objs = tls + ([tss] if tss else []) + objs + [o for o in data_objs if o not in tls]

    # Keep-list: force every reconstructed function to survive /OPT:REF so the
    # shell's image actually CONTAINS the matched code (not just links clean).
    # A /MAP lets us then verify their presence. Written as a response file
    # because there can be thousands of /INCLUDE directives.
    keep = matched_symbols()
    mapf = os.path.join(BUILD, "shell.map")
    keep_link = ["/MAP:" + mapf]
    if a.host:
        keep = set()
    if keep and not a.full:   # --full already keeps everything via /OPT:NOREF
        # /INCLUDE directives go inline; link() spools the whole line to a
        # response file, so the count is not command-line-length bound.
        keep_link = ["/INCLUDE:" + s for s in sorted(keep)] + keep_link
    extra_link = extra_link + keep_link

    log = os.path.join(BUILD, "link.log")
    print("  linking (base %s, /SUBSYSTEM:WINDOWS%s; keep-list %d fns) ..."
          % (IMAGE_BASE, ", /OPT:NOREF full image" if a.full else "", len(keep)))
    rc, out = link(objs, log, extra_link)

    if rc != 0 and "unresolved external" in out:
        print("  unresolved externals -> bootstrapping closure stubs ...")
        _t0 = _t.time()
        gen = run([sys.executable, os.path.join(TOOLS, "resolve_undefined.py"),
                   log, "--out", CLOSURE_STUBS] + trap)
        sys.stdout.write(gen.stdout)
        sys.stderr.write(gen.stderr)
        print("    stubs generated in %.0fs" % (_t.time() - _t0))
        if os.path.exists(CLOSURE_STUBS):
            _t0 = _t.time()
            o = compile_one(CLOSURE_STUBS)
            print("    closure_stubs.cpp compiled in %.0fs" % (_t.time() - _t0))
            if o is None:
                return 2
            objs.append(o)
            print("  relinking with closure stubs ...")
            rc, out = link(objs, log, extra_link)

    if rc != 0:
        sys.stderr.write("LINK FAILED (see %s):\n%s\n" % (log, out[-4000:]))
        return 3

    print("  LINK OK -> %s" % EXE)
    normalize_map(mapf, class_aliases(sources, {s: _obj_path(s)[0] for s in sources}))
    if keep:
        present = symbols_in_map(mapf, keep)
        print("  image presence: %d/%d matched functions in the shell%s"
              % (present, len(keep),
                 "" if present == len(keep) else "  !! some missing -- check "
                 + mapf))
        folded = icf_folded(mapf, keep)
        if folded:
            print("    (%d of them are /OPT:ICF-folded aliases sharing a body with "
                  "another matched function)" % folded)
    print()
    # Structural diff vs retail.
    pe = run([sys.executable, os.path.join(TOOLS, "pe_report.py"), EXE, RETAIL])
    sys.stdout.write(pe.stdout)
    sys.stderr.write(pe.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
