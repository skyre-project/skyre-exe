#!/usr/bin/env python3
r"""emu.py -- does a function of the source behave like the original? Both run in an emulator on the same made-up memory and are compared.

  python tools/emu.py --exe "<game folder>/SkyrimSE.exe" 140eec1a0             the source as it is in your checkout
  python tools/emu.py --exe ... 140eec1a0 --cases 300 --old main              also the version of the git ref `main`
  python tools/emu.py --exe ... 140eec1a0 --cfg my_case.py                    with your own test data (see below)

For a rewrite that no longer compiles to the same code as the original. (If it does, tools/score.py has already proven more.)
Needs unicorn (an emulator) and capstone (a disassembler): pip install unicorn capstone. And Visual C++ 14.16, like the build.

What it does
  1. Compiles the source file that holds the function (units/units.csv says which) and loads the object into the emulator, next to the original exe.
  2. For each case fills memory with objects: pointers to other objects, null, small numbers, floats. Every object has a vtable.
  3. Runs the original and ours with the same arguments. Neither may leave the function: every call is stopped, written down and answered with a made-up
     result, the same one on both sides. Only tiny functions of the original that call nothing are run, on both sides. Small helpers in the same source
     file that have no address of their own belong to the function.
  4. Compares the calls (which function, in which order, with which arguments), the memory before each call, what a pointer to a local variable points at if
     the called function reads it, the memory at the end, and the result. Floats may differ in the last bits.

What it prints: in how many cases both did the same, how many instructions were reached on each side, what was not reached, and the first difference in words.
Exit code: 0 equal, 1 different, 2 could not be tested (also when half of the cases or more stopped early).

What it cannot see -- "equal" is strong evidence, not a proof
  - Code that no case reached. Read the list of what was not reached, and write a --cfg file that gets there.
  - Cases in which both sides stop early, at a null pointer for example, say nothing about what comes after. They are counted apart.
  - The functions it calls are not run, except tiny ones that call nothing. A wrong idea of what they do, in the declaration or in the cfg, is the same on both sides.
  - Arguments of a call are compared by the declaration found in the source. Without one only the registers are looked at, and a difference is a remark.
  - A local passed to a virtual function, or to one whose reads can't be followed: if it starts differently that is a remark, the rest is not compared.
  - Other threads, the time, files, exceptions, and a result that depends on what an earlier function left on the stack.
  - What stands in a table that our object has a copy of (a vtable, a constant array): a pointer to it counts as the same.
  - Whether the original has a result at all. If the source declares one that the original doesn't set, "the result" is different: ret="void" tells the tool.
  - Whether a pointer is aligned: the emulator is more patient than some 16-byte instructions are.

The --cfg file is Python and has one function: build(emu) returns {address: {...}}. Everything is optional:
  args      function(c) -> list of arguments (int or float); c is the case. This is also the place to fill memory.
  ret       "void", "ptr", "int", "short", "bool", "float" or "double"
  sigs      {address: (ret, [argument sizes])}: 8, 4, 2, 1 bytes or "f", "d"      the functions it calls
  slots     {number: (ret, [sizes])}                                              the virtual functions it calls, by place in the vtable
  models    {address or "slot01b": function(c, *arguments) -> result}             what a called function does and returns; if it writes through a pointer
                                                                                  that it gets, the model has to do that too
  observe   {address: function(c, *arguments) -> tuple}                           more to compare at a call
  inline    (address, ..)     called functions to run instead of stopping, on both sides (the original's code, or a copy that ours has in the same file)
  constant  (address, ..)     global variables that keep the exe's value
  ignore    (address, ..)     calls that don't count
  maxcalls, limit             how many calls, and instructions between two calls, before a case is given up
  The case has: c.rng (random numbers of this case), c.obj(i) (address of object i of 1..63, emu.OSZ bytes each), c.alloc(size), c.skip(address, size)
  for bytes that don't count (padding, or what the original leaves unset; also from a model or observe function), and c.m, the memory:
  c.m.wq/wd/wf/w(address, value) write 8 bytes, 4 bytes, a float, bytes; c.m.q/d/r(address[, length]) read; c.m.cstr(address) reads a text.

    def build(emu):
        def args(c):
            c.m.wd(c.obj(1) + 0x10, c.rng.choice([0, 5]))          # a flag that decides about the way
            return [c.obj(1), c.rng.randrange(4)]
        return {0x140eec1a0: dict(args=args, ret="bool", models={"slot003": lambda c, this: c.obj(2)})}

What it prints about the original (addresses, calls) is for you. Never put code of the original into a commit, an issue or a pull request.
"""
import argparse, bisect, csv, functools, hashlib, importlib.util, io, math, os, random, re, shutil, struct, subprocess, sys, tarfile, tempfile, time, types

HERE = os.path.dirname(os.path.abspath(__file__))
FLAGS = ["/c", "/nologo", "/FC", "/O2", "/GS-", "/Gy", "/Gw", "/MD", "/EHsc", "/std:c++14", "/bigobj"]     # the project's
EQUAL, DIFFERENT, UNTESTED = 0, 1, 2

try:
    import capstone
    from capstone import x86
    from unicorn import Uc, UcError, UC_ARCH_X86, UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_MODE_64, UC_PROT_ALL
    from unicorn import x86_const as ux
except ImportError as missing:
    if not {"-h", "--help"} & set(sys.argv):
        print("emu: needs the emulator unicorn and the disassembler capstone (%s): pip install unicorn capstone" % missing, file=sys.stderr)
        sys.exit(UNTESTED)


class NotTested(Exception):
    pass


# ------------------------------------------------------------------------------------------------ the emulator's memory

IB = 0x140000000                                  # where the original exe stands
OURS = {"new": 0x150000000, "old": 0x158000000}   # our objects
OURS_SIZE = 0x400000
STUB = 0x160000000                                # a place for each imported function and each one we can't find
RET = 0x161000000                                 # where the function returns to
OBJ, OSZ, NOBJ = 0x300000000, 0x2000, 64          # the made-up objects
HEAP, HEAPSZ = 0x340000000, 0x400000
VTABLES, VCODE = 0x380000000, 0x390000000         # their vtables, and the code addresses in them
STK, STKSZ = 0x3C0000000, 0x100000
TEB = 0x3D0000000
TLS = TEB + 0x2000
M64 = (1 << 64) - 1

# Places in SkyrimSE.exe 1.7.104 that the emulator itself has to know
TLS_INDEX = 0x14369A278
HEAP_READY = 0x14369AC98                          # 2 = the game's memory manager is set up
ALLOC_TAG, STATIC_EPOCH = 0x768, 0x2A08           # in the thread's block: which part of the game allocates; the C++ runtime's epoch of static variables
EMPTY_STRING = 0x141B58020
RUNTIME = {"memcpy": 0x1415A97EC, "memset": 0x1415A97F8, "memcmp": 0x1415A9804, "memchr": 0x1415A9828, "strchr": 0x1415A97E0, "__RTDynamicCast": 0x1415A97DA,
           "__security_check_cookie": 0x1415A89E0, "__chkstk": 0x1415A7F70, "??3@YAXPEAX_K@Z": 0x1415A743C, "??3@YAXPEAX@Z": 0x1415A743C, "??2@YAPEAX_K@Z": 0x1415A973C, "atexit": 0x1415A7930, "_Init_thread_header": 0x1415A7D0C,
           "_Init_thread_footer": 0x1415A7CAC, "__ImageBase": IB}
KEEP_REGISTERS = {0x1415A89E0, 0x1415A7F70}       # these two don't touch the registers a caller may still use
SAME_CODE = {0x140157470: 0x140156960}            # two functions with one body: the linker may have picked either
NO_EFFECT = {0x1401C8190, 0x1401D2740, 0x140CE0CA0, 0x1415A96F0} | KEEP_REGISTERS     # empty destructors and the like: ours need not call them


class Exe:
    def __init__(self, path):
        try:
            with open(path, "rb") as fh:
                b = self.bytes = fh.read()
        except OSError as e:
            raise NotTested("cannot read %s: %s" % (path, e.strerror))
        if b[:2] != b"MZ":
            raise NotTested("%s is not an exe" % path)
        pe = struct.unpack_from("<I", b, 0x3C)[0]
        self.imports_rva = struct.unpack_from("<I", b, pe + 24 + 112 + 8)[0]
        self.size = struct.unpack_from("<I", b, pe + 24 + 56)[0]
        first = pe + 24 + struct.unpack_from("<H", b, pe + 20)[0]
        self.sections = []                        # (address, size in memory, size in the file, place in the file, flags, name)
        for i in range(struct.unpack_from("<H", b, pe + 6)[0]):
            o = first + 40 * i
            vs, va, rs, rp = struct.unpack_from("<IIII", b, o + 8)
            self.sections.append((IB + va, vs, rs, rp, struct.unpack_from("<I", b, o + 36)[0], b[o:o + 8].rstrip(b"\0").decode("latin1")))
        if self.read(RUNTIME["memset"], 2) != b"\xff\x25" or self.read(RUNTIME["memcpy"], 2) != b"\xff\x25":
            raise NotTested("%s is not SkyrimSE.exe 1.7.104, or its code cannot be read" % path)

    def section(self, a):
        return next((s for s in self.sections if s[0] <= a < s[0] + max(s[1], s[2])), None)

    def read(self, a, n):
        s = self.section(a)
        return self.bytes[s[3] + a - s[0]:s[3] + min(a - s[0] + n, s[2])] if s else b""

    def is_writable(self, a):
        s = self.section(a)
        return bool(s and s[4] & 0x80000000)


# ------------------------------------------------------------------------------------------------ the source

def text_of(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def without_comments(text):
    return re.sub(r"/\*.*?\*/", "", text, flags=re.S)


SIZE8 = re.compile(r"size_t|SIZE_T|u?int64_t|[us]64|u?intptr_t|ptrdiff_t|DWORD64|ULONG64|ULONG_PTR|LONG_PTR|FARPROC|WPARAM|LPARAM|SOCKET|longlong|undefined8|LP[A-Z]+|H[A-Z]{3,}")


def width(t):
    """bytes of a parameter's type, "f" and "d" for the two kinds of float"""
    t = re.sub(r"\b(const|volatile|struct|enum)\b", "", t).strip()
    if "*" in t or "&" in t or "(" in t:
        return 8
    w = t.split()
    last = w[-1] if w else ""
    if "float" in w or last in ("hkReal", "FLOAT", "f32"):
        return "f"
    if "double" in w:
        return "d"
    if "__m128" in w or t.startswith(("long long", "unsigned long long", "__int64", "unsigned __int64")) or SIZE8.fullmatch(last):
        return 8
    if "bool" in w or "char" in w or last in ("uint8_t", "int8_t", "BYTE", "byte", "u8", "s8", "uchar", "UCHAR", "undefined1"):
        return 1
    if "short" in w or last in ("uint16_t", "int16_t", "WORD", "u16", "s16", "ushort", "USHORT", "undefined2"):
        return 2
    return 4


def split_parameters(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        depth += (ch in "(<") - (ch in ")>")
        if ch == "," and not depth:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    return [p.strip() for p in out + [cur] if p.strip() and p.strip() not in ("void", "...")]


def signature(result, parameters):
    sizes = []
    for p in split_parameters(parameters):
        p = p.split("=")[0].strip()
        named = len(p.split()) > 1 and not p.endswith(("*", "&")) and p.split()[-1] not in ("int", "char", "long", "short", "bool", "float", "double")
        sizes.append(width(re.sub(r"(?<=[\s*&])\w+$", "", p) if named else p))
    r = re.sub(r"\b(static|inline|virtual|SKD_METHOD|__declspec\(\w+\)|__fastcall|__cdecl)\b", "", result).strip()
    if r == "void":
        return "void", sizes
    return {8: "ptr", 4: "int", 2: "short", 1: "bool", "f": "float", "d": "double"}[width(r)], sizes


class Source:
    """a checkout of SkyRE, or a part of it taken from a git ref"""
    def __init__(self, root):
        self.root = root
        self.inc = os.path.join(root, "include")
        names = text_of(os.path.join(root, "src", "names", "function_names.cpp"))
        self.names = {n: int(v, 16) for n, v in re.findall(r"alternatename:(\w+)(?:@@\d+)?=sub_(14[0-9a-f]{7})", names)}       # what the source calls functions by
        self.name_of = {}
        for n, v in self.names.items():
            self.name_of.setdefault(v, n)
        self.globals = {n: int(v, 16) for n, v in re.findall(r"^#define (\w+) DAT_(14[0-9a-f]{7})", text_of(os.path.join(self.inc, "global_names.h")), re.M)}
        self.sigs = {}                            # of class methods, from the comments in the headers
        self._method = {}

    def units(self):
        path = os.path.join(self.root, "units", "units.csv")
        if not os.path.exists(path):
            raise NotTested("%s not found: is --skyre the SkyRE source checkout?" % path)
        with open(path, encoding="utf-8") as fh:
            return {int(r["va"], 16): r for r in csv.DictReader(fh)}

    def method(self, decorated):
        """address of a class method by its decorated name: its declaration in include/types ends with the comment `// sub_<address>`"""
        if decorated not in self._method:
            self._method[decorated] = None
            m = re.match(r"\?(\w+)@(\w+)@@", decorated)
            for line in text_of(os.path.join(self.inc, "types", m[2] + ".h")).split("\n") if m else ():
                x = re.search(r"^\s*(.*?)\b%s\((.*)\)[^()]*;.*//.*?sub_(14[0-9a-f]{7})" % re.escape(m[1]), line)
                if x:
                    va = self._method[decorated] = int(x[3], 16)
                    r, sizes = signature(without_comments(x[1]), without_comments(x[2]))
                    self.sigs[va] = r, sizes if re.search(r"\bstatic\b", x[1]) else [8] + sizes
                    break
        return self._method[decorated]

    def declarations(self, text):
        """{address: signature} of the extern "C" functions declared in a file and in the headers it includes"""
        out, seen, todo = {}, set(), [text]
        while todo:
            t = todo.pop()
            for h in re.findall(r'^\s*#\s*include\s*"([^"]+)"', t, re.M):
                if h not in seen and not h.startswith("types/"):
                    seen.add(h)
                    todo.append(text_of(os.path.join(self.inc, h)))
            for m in re.finditer(r'extern "C"\s+([\w:<>\s*&]+?)\s*\b(\w+)\(((?:[^()]|\([^()]*\))*)\)', without_comments(t)):
                va = int(m[2][4:], 16) if re.fullmatch(r"sub_14[0-9a-f]{7}", m[2]) else self.names.get(m[2]) or RUNTIME.get(m[2])
                if va:
                    out.setdefault(va, signature(m[1], m[3]))
        return out

    def own_signature(self, text, va):
        """of the function itself, when it is a class method with SKD_FN(va)"""
        m = re.search(r"^([^\n;{}#/]*?)\b(\w+)::(~?\w+)\(([^{;]*)\)\s*(?:const)?\s*(?:noexcept)?\s*\{\s*SKD_FN\(%x\)" % va, without_comments(text), re.M)
        if not m:
            return None
        r, sizes = signature(m[1].strip() or "void*", re.sub(r"\s+", " ", m[4]))
        is_static = re.search(r"static[^\n;]*\b%s\(" % re.escape(m[3]), text_of(os.path.join(self.inc, "types", m[2] + ".h")))
        return r, sizes if is_static else [8] + sizes


# ------------------------------------------------------------------------------------------------ the compiler

def toolset():
    """the environment of Visual C++ 14.16: cl on PATH, SKYRE_VCVARS, or what vswhere finds"""
    if shutil.which("cl"):
        r = subprocess.run(["cl"], capture_output=True, text=True, errors="replace")
        if "19.16." in r.stderr + r.stdout:
            return dict(os.environ)
    vcvars = os.environ.get("SKYRE_VCVARS")
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"), "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if not vcvars and os.path.exists(vswhere):
        found = subprocess.run([vswhere, "-all", "-products", "*", "-property", "installationPath"], capture_output=True, text=True, timeout=60).stdout
        for inst in filter(None, map(str.strip, found.split("\n"))):
            tools = os.path.join(inst, "VC", "Tools", "MSVC")
            if os.path.isdir(tools) and any(v.startswith("14.16.") for v in os.listdir(tools)):
                vcvars = os.path.join(inst, "VC", "Auxiliary", "Build", "vcvars64.bat")
                break
    if not vcvars or not os.path.exists(vcvars):
        raise NotTested("no Visual C++ toolset 14.16 found (install the VS 2017 v141 tools, or set SKYRE_VCVARS to vcvars64.bat)")
    out = subprocess.run('cmd /c ""%s" -vcvars_ver=14.16 >nul && set"' % vcvars, shell=True, capture_output=True, text=True, errors="replace", timeout=300).stdout
    env = dict(l.split("=", 1) for l in out.splitlines() if "=" in l and not l.startswith("="))
    if not any(k.upper() == "INCLUDE" for k in env):
        raise NotTested("%s did not set up the toolset" % vcvars)
    return env


def compile_file(env, source, rel, obj):
    path = os.path.join(source.root, *rel.split("/"))
    cl = shutil.which("cl", path=next((v for k, v in env.items() if k.upper() == "PATH"), None)) or "cl"
    r = subprocess.run([cl] + FLAGS + ["/I" + source.inc, "/Fo" + obj, path], env=env, capture_output=True, text=True, errors="replace", cwd=os.path.dirname(obj), timeout=1200)
    if r.returncode:
        errors = [l.strip() for l in r.stdout.split("\n") if "error" in l] or [r.stdout[-500:]]
        raise NotTested("%s does not compile:\n    %s" % (rel, "\n    ".join(errors[:6])))


def checkout(source, ref, folders, to):
    """the headers and the given folders of a git ref, in a folder of their own"""
    r = subprocess.run(["git", "-C", source.root, "archive", "--format=tar", ref, "--", "include", "src/names", "units"] + folders, capture_output=True)
    if r.returncode:
        raise NotTested("git archive %s: %s" % (ref, r.stderr.decode("utf-8", "replace").strip()))
    with tarfile.open(fileobj=io.BytesIO(r.stdout)) as t:
        if hasattr(tarfile, "data_filter"):
            t.extractall(to, filter="data")
        else:
            t.extractall(to)
    return Source(to)


# ------------------------------------------------------------------------------------------------ our object, loaded

def thread_place(n):
    """where a thread variable of the source stands in the thread's block: its name ends with that (tls_6a0), or it is one of the many names for the
    allocation tag. None: not known"""
    m = re.search(r"(?<![m0-9])([25-9][0-9a-f]{2,3})$", n)
    if m:
        return int(m[1], 16)
    if n.endswith("_epoch"):
        return STATIC_EPOCH
    return ALLOC_TAG if re.search(r"[tT]ag(_m\w+)?$", n) else {"core1_tlsAllocFlag": 0x6A9, "core1_tlsMMInitDepth": 0x6B0}.get(n)


class Obj:
    """a COFF object: every section gets an address. Calls to functions of the game go to the original's address, whether ours has them or not."""
    def __init__(self, path, base, source, machine, inline, own):
        with open(path, "rb") as fh:
            b = fh.read()
        if b[:4] == b"\0\0\xff\xff":              # /bigobj
            nsec, sym, nsym = struct.unpack_from("<III", b, 44)
            head, ssize = 56, 20
        else:
            nsec = struct.unpack_from("<H", b, 2)[0]
            sym, nsym = struct.unpack_from("<II", b, 8)
            head, ssize = 20, 18
        strings = sym + ssize * nsym

        def cstr(o):
            return b[o:b.index(b"\0", o)].decode("latin1")

        def name(raw):
            return cstr(strings + struct.unpack_from("<I", raw, 4)[0]) if raw[:4] == b"\0\0\0\0" else raw.rstrip(b"\0").decode("latin1")

        syms = []
        while len(syms) < nsym:
            o = sym + ssize * len(syms)
            syms.append((name(b[o:o + 8]), struct.unpack_from("<I", b, o + 8)[0], struct.unpack_from("<i" if ssize == 20 else "<h", b, o + 12)[0]))
            syms += [None] * b[o + ssize - 1]
        self.mem, self.code, self.tables, self.syms, self.own_thread_variables = [], [], set(), {}, {}
        directives, place, cur = "", [], base + 0x1000
        for i in range(nsec):
            o = head + 40 * i
            sname = b[o:o + 8].rstrip(b"\0").decode("latin1")
            size, raw, rel = struct.unpack_from("<III", b, o + 16)
            nrel, flags = struct.unpack_from("<H", b, o + 32)[0], struct.unpack_from("<I", b, o + 36)[0]
            if sname == ".drectve":
                directives += b[raw:raw + size].decode("latin1")
            if flags & 0x01000000:                # more than 65535 relocations
                nrel, rel = struct.unpack_from("<I", b, rel)[0] - 1, rel + 10
            if sname.startswith((".debug", ".drectve", ".chks")):
                place.append(None)
                continue
            cur = (cur + 63) & ~63
            place.append((cur, bytearray(b[raw:raw + size]) if raw else bytearray(size), rel, nrel))
            if flags & 0x20:
                self.code.append((cur, size))
            cur += size
        if cur > base + OURS_SIZE:
            raise NotTested("the object is too big for the emulator")
        self.alt = dict(re.findall(r'/alternatename:([^=\s"]+)=([^\s"]+)', directives))
        for y in syms:
            if y and y[2] > 0 and place[y[2] - 1]:
                self.syms.setdefault(y[0], place[y[2] - 1][0] + y[1])
        address_of = {t: int(a[4:], 16) for a, t in self.alt.items() if re.fullmatch(r"sub_14[0-9a-f]{7}", a)}

        def resolve(y):
            n, value, section = re.sub(r"@@\d+$", "", y[0]), y[1], y[2]           # name@@72: __vectorcall
            m = re.fullmatch(r"sub_(14[0-9a-f]{7})", n)
            va = int(m[1], 16) if m else address_of.get(n) or source.names.get(n)
            if va and va not in inline and va != own:
                return va
            if section > 0:
                return place[section - 1][0] + value if place[section - 1] else 0
            for k in (n, self.alt.get(n), "sub_%x" % va if va else None, self.alt.get("sub_%x" % va) if va else None):
                if k in self.syms:
                    return self.syms[k]
            if va and va != own:                  # to be run, and ours calls it instead of having a copy
                return va
            m = None if n.startswith("__imp_") else re.search(r"_(14[0-9a-fA-F]{7})$", n) or re.search(r"_(14[0-9a-f]{7})$", self.alt.get(n, ""))
            if m:                                 # DAT_<address>, vtbl_<address>
                return int(m[1], 16)
            return (TLS_INDEX if n == "_tls_index" else 0) or source.globals.get(n) or RUNTIME.get(n) or source.method(n) or machine.stub(n)

        for p in place:
            if not p:
                continue
            at, data, rel, nrel = p
            for k in range(nrel):
                o, si, kind = struct.unpack_from("<IIH", b, rel + 10 * k)
                y = syms[si]
                if kind == 0xB:                   # a thread variable
                    v = thread_place(y[0])
                    if v is None:                 # one of our own: behind those of the game
                        v = self.own_thread_variables.setdefault(y[0], 0x2E00 + 16 * len(self.own_thread_variables))
                    struct.pack_into("<I", data, o, (struct.unpack_from("<I", data, o)[0] + v) & 0xFFFFFFFF)
                    continue
                if kind == 0xA:
                    continue
                t = resolve(y)
                if kind == 1:
                    struct.pack_into("<Q", data, o, (struct.unpack_from("<Q", data, o)[0] + t) & M64)
                elif kind == 3:
                    struct.pack_into("<I", data, o, (struct.unpack_from("<I", data, o)[0] + t - IB) & 0xFFFFFFFF)
                    self.tables.add(at + o)       # inside an instruction, or in a switch table
                elif 4 <= kind <= 9:
                    struct.pack_into("<i", data, o, struct.unpack_from("<i", data, o)[0] + t - (at + o + kind))
                else:
                    raise NotTested("the object has a relocation of type %x, which this tool doesn't know" % kind)
            self.mem.append((at, bytes(data)))

    def entry(self, va):
        n = "sub_%x" % va
        for k in (n, self.alt.get(n)):
            if k in self.syms:
                return self.syms[k]
        k = next((k for k in self.syms if n in k), None)
        if k is None:
            raise NotTested("the compiled file does not define %s" % n)
        return self.syms[k]


# ------------------------------------------------------------------------------------------------ the machine

class Machine:
    def __init__(self, exe, source, starts):
        self.exe, self.source, self.starts, self.tiny, self.stopped, self.pieces = exe, source, starts, {}, set(), set()      # starts: the original's functions and their sizes
        self.sorted, self.md = sorted(starts), capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.md.detail = True
        u = self.u = Uc(UC_ARCH_X86, UC_MODE_64)
        u.mem_map(IB, (exe.size + 0xFFFF) & ~0xFFFF, UC_PROT_ALL)
        for va, _, rs, rp, _, _ in exe.sections:
            u.mem_write(va, exe.bytes[rp:rp + rs])
        for a, n in ((OBJ, OSZ * NOBJ), (HEAP, HEAPSZ), (VTABLES, 0x100000), (VCODE, 0x100000), (STK, STKSZ), (TEB, 0x10000), (OURS["new"], OURS_SIZE),
                     (OURS["old"], OURS_SIZE), (STUB, 0x100000), (RET, 0x1000)):
            u.mem_map(a, n, UC_PROT_ALL)
        for k in range(NOBJ):
            u.mem_write(VTABLES + k * 0x1000, b"".join(struct.pack("<Q", VCODE + k * 0x1000 + 8 * i) for i in range(512)))
        for a in (VCODE, STUB):
            u.mem_write(a, b"\xf4" * 0x100000)
        u.mem_write(TEB + 0x58, struct.pack("<Q", TEB + 0x1000))
        u.mem_write(TEB + 0x1000, struct.pack("<Q", TLS))
        u.mem_write(TEB + 0x30, struct.pack("<Q", TEB))
        u.reg_write(ux.UC_X86_REG_GS_BASE, TEB)
        u.mem_write(RET, b"\xf4")
        self.stubs, self.stub_name, self.iat = {}, {}, {}
        self.setting, self.allowed, self.reached, self.journal, self.writes, self.new, self.late, self.base = False, [], set(), {}, {}, {}, [], []
        self.stack, self.passed, self.now = {}, {}, 0      # when a byte of the stack was written, when a local was passed by address, in calls
        imp = exe.imports_rva
        while True:                               # an imported function becomes a stub with its name
            names, _, _, dll, slots = struct.unpack("<5I", u.mem_read(IB + imp, 20))
            if not dll:
                break
            for k in range(1 << 16):
                v = struct.unpack("<Q", u.mem_read(IB + (names or slots) + 8 * k, 8))[0]
                if not v:
                    break
                self.iat["ordinal%d" % (v & 0xFFFF) if v >> 63 else self.cstr(IB + v + 2).decode("latin1")] = IB + slots + 8 * k
            imp += 20
        for n, a in self.iat.items():
            u.mem_write(a, struct.pack("<Q", self.stub(n)))
        u.hook_add(UC_HOOK_CODE, self.on_original, begin=IB, end=IB + exe.size)
        for a, n in ((VCODE, 0x100000), (OBJ, OSZ * NOBJ), (STUB, 0x100000), (RET, 16)):
            u.hook_add(UC_HOOK_CODE, self.on_outside, begin=a, end=a + n)
        u.hook_add(UC_HOOK_MEM_WRITE, self.on_write)
        u.hook_add(UC_HOOK_BLOCK, self.on_block, begin=IB, end=OURS["old"])

    def stub(self, n):
        if n.startswith("__imp_"):                # a slot that holds the address
            if n[6:] in self.iat:
                return self.iat[n[6:]]
            if n not in self.stubs:
                a = self.stubs[n] = STUB + 0xF0000 + 8 * len(self.stubs)
                self.u.mem_write(a, struct.pack("<Q", self.stub(n[6:])))
            return self.stubs[n]
        if n not in self.stubs:
            a = self.stubs[n] = STUB + 0x100 + 0x20 * len(self.stubs)
            self.stub_name[a] = n
        return self.stubs[n]

    def called(self, a):
        """what stands at a called address: an address of the original, the name of an imported function, None for a function that only returns"""
        for _ in range(4):
            if a in self.stub_name:
                n = self.stub_name[a]
                return RUNTIME.get(n) or self.source.names.get(n) or n
            if not IB <= a < IB + self.exe.size:
                return a
            b = bytes(self.u.mem_read(a, 6))
            if b[0] == 0xE9:
                a += 5 + struct.unpack("<i", b[1:5])[0]
            elif b[:2] == b"\xff\x25":
                if a in RUNTIME.values():
                    return a
                a = self.q(a + 6 + struct.unpack("<i", b[2:])[0])
            elif b[0] == 0xC3 or b[:3] == b"\xc2\0\0":
                return None
            else:
                return SAME_CODE.get(a, a)
        return a

    def stop_the_clock(self, at, data):
        """rdtsc would give another time in each run: it gives 0 here (xor eax, eax)"""
        if b"\x0f\x31" in data:
            for i in self.md.disasm(bytes(data), at):
                if i.mnemonic == "rdtsc":
                    self.u.mem_write(i.address, b"\x31\xc0")

    def load(self, obj):
        for at, data in obj.mem:
            if data:
                self.u.mem_write(at, data)
                self.stop_the_clock(at, data)
        self.u.ctl_flush_tb()

    def is_tiny(self, a):
        """a function of the original that is a few instructions long and calls nothing: it can be run instead of made up"""
        if a not in self.tiny:
            n = self.starts.get(a, 0)
            code = list(self.md.disasm(self.exe.read(a, n), a)) if 0 < n <= 48 else []
            self.tiny[a] = bool(code) and code[-1].mnemonic == "ret" and code[0].mnemonic != "ret" and not any(
                i.mnemonic == "call" or i.mnemonic[0] == "j" and not (re.fullmatch(r"0x[0-9a-f]+", i.op_str) and a <= int(i.op_str, 16) < a + n) for i in code)
        return self.tiny[a]

    def on_original(self, u, a, size, _):
        if not any(b <= a < e for b, e in self.allowed):
            if a in self.starts and a not in self.stopped and self.is_tiny(a):
                self.allowed.append((a, a + self.starts[a]))
                return
            i = bisect.bisect_right(self.sorted, a)
            if self.sorted[i - 1] != a and self.exe.section(a)[5] == ".text" and self.called(a) == a:
                self.pieces.add((a, self.sorted[i]))
                self.allowed.append((a, self.sorted[i]))                       # not the start of a function: the running one goes on here
                return
            self.outside = a
            u.emu_stop()

    def on_outside(self, u, a, size, _):
        self.outside = a
        u.emu_stop()

    def on_block(self, u, a, size, _):
        self.reached.add((a, size))

    def on_write(self, u, access, a, size, value, _):
        self.note(a, (value & ((1 << 8 * size) - 1)).to_bytes(size, "little") if size <= 8 else None, size)

    def note(self, a, data, size):
        if STK <= a < STK + STKSZ:
            self.stack.update(dict.fromkeys(range(a, a + size), self.now))
            return
        old = bytes(self.u.mem_read(a, size))
        if self.setting:
            self.base.append((a, old))
            return
        for i in range(size):
            self.journal.setdefault(a + i, old[i])
        if data is None:                          # 16 bytes at once: read back later
            self.late.append((a, size))
        else:
            for i in range(size):
                self.writes[a + i] = self.new[a + i] = data[i]

    def flush(self):
        for a, n in self.late:
            for i, v in enumerate(self.u.mem_read(a, n)):
                self.writes[a + i] = self.new[a + i] = v
        self.late = []

    def undo(self):
        for a, v in self.journal.items():
            self.u.mem_write(a, bytes([v]))
        for a, d in reversed(self.base):
            self.u.mem_write(a, d)
        self.journal, self.base = {}, []

    # for cfg files
    def r(self, a, n):
        if n > 0x20000:                           # a made-up size: nobody has that much
            raise UcError(6)
        return bytes(self.u.mem_read(a, n))

    def q(self, a):
        return struct.unpack("<Q", self.r(a, 8))[0]

    def d(self, a):
        return struct.unpack("<I", self.r(a, 4))[0]

    def w(self, a, data):
        if len(data) > 0x20000:
            raise UcError(7)
        self.note(a, data, len(data))
        self.u.mem_write(a, bytes(data))

    def wq(self, a, v):
        self.w(a, struct.pack("<Q", v & M64))

    def wd(self, a, v):
        self.w(a, struct.pack("<I", v & 0xFFFFFFFF))

    def wf(self, a, v):
        self.w(a, struct.pack("<f", v))

    def cstr(self, a, limit=400):
        out = b""
        while len(out) < limit:
            c = self.r(a + len(out), 1)
            if c == b"\0":
                break
            out += c
        return out


OWN_DATA = "a table of ours"                      # a vtable or a constant that our object has a copy of


def is_text(b):
    return bool(b) and all(32 <= c < 127 or c in (9, 10, 13) for c in b)


def mix(*a):
    return int.from_bytes(hashlib.blake2b(repr(a).encode(), digest_size=8).digest(), "little")


class Case:
    """one made-up memory, the same for every side"""
    def __init__(self, machine, cfg, sigs, seed, variables):
        self.m, self.cfg, self.sigs, self.seed, self.variables = machine, cfg, sigs, seed, variables
        self.rng, self.heap, self.skipped = random.Random(seed), HEAP + 0x100, set()

    def obj(self, i=None):
        return OBJ + OSZ * (self.rng.randrange(1, NOBJ) if i is None else i)

    def value(self, rng, weights):
        kind = rng.choices("pnif", weights)[0]
        if kind == "p":
            return OBJ + OSZ * rng.randrange(1, NOBJ)
        if kind == "n":
            return 0
        if kind == "i":
            return rng.randrange(0, 5) | rng.randrange(0, 5) << 32
        return struct.unpack("<Q", struct.pack("<ff", rng.uniform(-50, 50), rng.uniform(-50, 50)))[0]

    def setup(self):
        m, rng = self.m, self.rng
        weights = ((45, 25, 20, 10), (80, 8, 8, 4), (25, 50, 20, 5), (35, 10, 50, 5))[self.seed % 4]
        n = 0x400 // 8
        for i in range(NOBJ):
            d = [self.value(rng, weights) for _ in range(n)]
            d[0] = VTABLES + i * 0x1000
            m.w(OBJ + i * OSZ, struct.pack("<%dQ" % n, *d))
        for va, size in self.variables.items():
            if size >= 8:
                m.wq(va, self.value(rng, (70, 15, 15, 0)))
            else:
                m.w(va, struct.pack("<I", rng.randrange(0, 4))[:size])
        m.wd(TLS_INDEX, 0)
        m.wd(HEAP_READY, 2 if mix(self.seed, "heap") % 6 else 0)
        m.w(TLS, bytes(0x3000))
        m.wd(TLS + ALLOC_TAG, 0x7777)
        m.wd(TLS + STATIC_EPOCH, 0x7FFFFFFF)
        self.args = self.cfg["args"](self)

    def skip(self, a, n):
        """these bytes don't count, whoever writes them: padding, or a member that the original leaves unset"""
        self.skipped.update(range(a, a + n))

    def alloc(self, n):
        a = self.heap
        self.heap += (n + 31) & ~15
        self.m.w(a, bytes([mix(self.seed, a) & 0xFF]) * n)
        return a

    def plain(self, v):
        """a value without what may differ: pointers to the stack, and texts by what they say"""
        if STK <= v < STK + STKSZ:
            return "a local"
        if OURS["new"] <= v < STUB:
            t = self.m.cstr(v)
            return "text %r" % t.decode("latin1") if is_text(t) else OWN_DATA
        s = self.m.exe.section(v) if IB <= v < IB + self.m.exe.size else None
        if s and s[5] == ".rdata" or v == EMPTY_STRING:
            t = self.m.cstr(v)
            if v == EMPTY_STRING or is_text(t):
                return "text %r" % t.decode("latin1")
        return v


# ------------------------------------------------------------------------------------------------ functions everybody calls

def text_order(fold, limited):
    def model(c, a, b, *size):
        x, y = c.m.cstr(a), c.m.cstr(b)
        if limited:
            x, y = x[:size[0]], y[:size[0]]
        if fold:
            x, y = x.lower(), y.lower()
        return (x > y) - (x < y) & 0xFFFFFFFF
    return model


def found(a, i):
    return a + i if i >= 0 else 0


def copy(c, to, source, n):
    if n:
        c.m.w(to, c.m.r(source, n))
    return to


def fill(c, to, v, n):
    if n > 0x20000:
        raise UcError(7)
    if n:
        c.m.w(to, bytes([v & 255]) * n)
    return to


def order(c, a, b, n):
    x, y = (c.m.r(a, n), c.m.r(b, n)) if n else (b"", b"")
    return (x > y) - (x < y) & 0xFFFFFFFF


def allocate(c, manager, n, *a):                  # now and then there is no memory
    c.allocations = getattr(c, "allocations", 0) + 1
    return 0 if mix(c.seed, "none", c.allocations) % 12 == 0 else c.alloc(n)


def number(f):
    def model(c, *a):
        try:
            return float(f(*a))
        except (ValueError, OverflowError, ZeroDivisionError):
            return 0.0
    return model


R = RUNTIME
SIGNATURES = {R["memcpy"]: ("ptr", [8, 8, 8]), R["memset"]: ("ptr", [8, 4, 8]), R["memcmp"]: ("int", [8, 8, 8]), R["memchr"]: ("ptr", [8, 4, 8]), R["strchr"]: ("ptr", [8, 4]),
              R["__RTDynamicCast"]: ("ptr", [8, 4, 8, 8, 4]), R["??3@YAXPEAX@Z"]: ("void", [8]), R["??2@YAPEAX_K@Z"]: ("ptr", [8]), R["atexit"]: ("int", [8]),
              R["_Init_thread_header"]: ("void", [8]), R["_Init_thread_footer"]: ("void", [8]),
              0x140CDE250: ("ptr", [8, 8, 4, 1]), 0x140CDE810: ("void", [8, 8]), 0x140CDE6A0: ("void", [8, 8, 1])}      # the memory manager: allocate, set up, free
MODELS = {R["memcpy"]: copy, R["memset"]: fill, R["memcmp"]: order, R["memchr"]: lambda c, a, v, n: found(a, c.m.r(a, n).find(bytes([v & 255]))) if n else 0,
          R["strchr"]: lambda c, a, v: found(a, c.m.cstr(a).find(bytes([v & 255]))), 0x140CDE250: allocate, R["??2@YAPEAX_K@Z"]: lambda c, n: c.alloc(n)}
IMPORTS = {                                       # name: (signature, model or None)
    "memmove": (("ptr", [8, 8, 8]), copy), "strlen": (("ptr", [8]), lambda c, a: len(c.m.cstr(a))),
    "strcmp": (("int", [8, 8]), text_order(False, False)), "strncmp": (("int", [8, 8, 8]), text_order(False, True)),
    "_stricmp": (("int", [8, 8]), text_order(True, False)), "_strnicmp": (("int", [8, 8, 8]), text_order(True, True)),
    "strstr": (("ptr", [8, 8]), lambda c, a, b: found(a, c.m.cstr(a).find(c.m.cstr(b)))), "strrchr": (("ptr", [8, 4]), lambda c, a, v: found(a, c.m.cstr(a).rfind(bytes([v & 255])))),
    "tolower": (("int", [4]), lambda c, x: x + 32 if 65 <= x <= 90 else x), "toupper": (("int", [4]), lambda c, x: x - 32 if 97 <= x <= 122 else x),
    "_errno": (("ptr", []), lambda c: TEB + 0x8000), "GetCurrentThreadId": (("int", []), lambda c: 77), "GetLastError": (("int", []), None), "SetLastError": (("void", [4]), None),
    "Sleep": (("void", [4]), None), "WaitForSingleObject": (("int", [8, 4]), None), "malloc": (("ptr", [8]), None), "free": (("void", [8]), None)}
for n in ("EnterCriticalSection", "LeaveCriticalSection", "InitializeCriticalSection", "DeleteCriticalSection", "OutputDebugStringA"):
    IMPORTS[n] = ("void", [8]), None
for n in ("QueryPerformanceCounter", "CloseHandle", "SetEvent", "ResetEvent"):
    IMPORTS[n] = ("int", [8]), None
for n in "sin cos tan asin acos atan atan2 sqrt exp log log10 pow fmod floor ceil".split():
    k = 2 if n in ("atan2", "pow", "fmod") else 1
    IMPORTS[n], IMPORTS[n + "f"] = (("double", ["d"] * k), number(getattr(math, n))), (("float", ["f"] * k), number(getattr(math, n)))
NO_RETURN = {"_invalid_parameter_noinfo_noreturn", "abort", "terminate", "exit", "_exit", "__std_terminate", "_CxxThrowException"}
PURE = {R["memcpy"], R["memset"], R["memcmp"], R["memchr"], R["strchr"], "memmove", "strlen", "strcmp", "strncmp", "_strnicmp", "strstr", "strrchr", "_errno", "toupper", "tolower"}


# ------------------------------------------------------------------------------------------------ one run

class Call:
    """name, arguments, what was written to memory since the last call, registers (where the signature is unknown), what pointers to locals point at"""
    def __init__(self, name, key, args, writes, registers, locals_):
        self.name, self.key, self.args, self.writes, self.registers, self.locals = name, key, args, writes, registers, locals_


class Run:
    def __init__(self, end, calls, writes, result):
        self.end, self.calls, self.writes, self.result = end, calls, writes, result


INT = ("RCX", "RDX", "R8", "R9")


def points_at(m, case, p):
    """what a pointer to a local points at: 128 bytes, None where nobody wrote since it was last passed on (that is left over, or was compared
    then); pointers and texts as in Case.plain"""
    out, since = [], m.passed.get(p, -1)
    m.passed[p] = m.now
    for k in range(0, 0x80, 8):
        w = [m.stack.get(p + k + i, -1) > since for i in range(8)]
        try:
            b = m.r(p + k, 8)
        except UcError:
            break
        if all(w):
            try:
                v = case.plain(struct.unpack("<Q", b)[0])
            except UcError:
                v = 0
            if isinstance(v, str):
                out += [v] * 8
                continue
        out += [x if y else None for x, y in zip(b, w)]
    return out


def stop_place(m, entry):
    """where the machine stands, for the message about a case that stopped early: the instruction, and the address it wanted"""
    u, pc = m.u, m.u.reg_read(ux.UC_X86_REG_RIP)
    try:
        i = next(m.md.disasm(bytes(u.mem_read(pc, 15)), pc), None)
    except UcError:
        return ": a jump or call to %x, where nothing is" % pc
    if i is None:
        return " at %x" % pc
    place = "+%x of ours" % (pc - entry) if pc >= OURS["new"] else "%x" % pc
    wanted = []
    for o in i.operands:
        if o.type == x86.X86_OP_MEM and i.mnemonic != "lea":
            read = lambda r: u.reg_read(getattr(ux, "UC_X86_REG_" + i.reg_name(r).upper()))
            a = o.mem.disp + (pc + i.size if o.mem.base == x86.X86_REG_RIP else read(o.mem.base) if o.mem.base else 0)
            wanted.append("%x" % (a + (read(o.mem.index) * o.mem.scale if o.mem.index else 0) & M64))
    return " at %s (%s %s%s)" % (place, i.mnemonic, i.op_str, ", address " + wanted[0] if wanted else "")


def guessed_results(calls, cfg):
    """the calls whose results were made up, latest first: one of them may have given the bad value"""
    names = list(dict.fromkeys(c.name for c in reversed(calls) if c.key not in cfg.get("models", {}) and c.key not in MODELS and c.key not in IMPORTS))
    return ". Results made up before (no model in the cfg), latest first: %s%s" % (", ".join(names[:4]), ", .." if len(names) > 4 else "") if names else ""


def run(m, case, entry, allowed, returns, patience=1):
    u, cfg = m.u, case.cfg
    m.journal, m.writes, m.new, m.late, m.base, m.allowed = {}, {}, {}, [], [], list(allowed)
    m.setting = True
    case.setup()
    m.setting = False
    m.stack, m.passed, m.now = {}, {}, 0
    calls, count = [], {}
    u.mem_write(STK + STKSZ - 0x8000, b"\xb5" * 0x7000)
    sp = ((STK + STKSZ - 0x1000 - 8 * 12) & ~15) - 8
    ireg = [getattr(ux, "UC_X86_REG_" + r) for r in INT]
    xreg = [ux.UC_X86_REG_XMM0 + i for i in range(4)]
    for r in "RAX RBX RCX RDX RSI RDI RBP R8 R9 R10 R11 R12 R13 R14 R15".split():
        u.reg_write(getattr(ux, "UC_X86_REG_" + r), 0xDEADBEEFDEADBEEF)
    for i in range(16):
        u.reg_write(ux.UC_X86_REG_XMM0 + i, 0x7FC000017FC000017FC000017FC00001)
    u.reg_write(ux.UC_X86_REG_MXCSR, 0x1F80)
    u.mem_write(sp, struct.pack("<Q", RET))
    top = sp                                      # the return address; the arguments from the fifth on stand at top + 0x28
    for i, a in enumerate(case.args):
        bits = struct.unpack("<I", struct.pack("<f", a))[0] if isinstance(a, float) else int(a) & M64
        if i < 4:
            u.reg_write(xreg[i] if isinstance(a, float) else ireg[i], bits)
        else:
            u.mem_write(sp + 8 + 8 * i, struct.pack("<Q", bits))
    u.reg_write(ux.UC_X86_REG_RSP, sp)
    pc, started = entry, time.time()

    def argument(i, w, sp):
        if w in ("f", "d"):
            v = (u.reg_read(xreg[i]) if i < 4 else m.q(sp + 8 + 8 * i)) & M64
            return struct.unpack("<d", struct.pack("<Q", v))[0] if w == "d" else struct.unpack("<f", struct.pack("<I", v & 0xFFFFFFFF))[0]
        return (u.reg_read(ireg[i]) if i < 4 else m.q(sp + 8 + 8 * i)) & ((1 << 8 * w) - 1)

    while True:
        m.outside = None
        try:
            u.emu_start(pc, 0, count=cfg.get("limit", 60000) * patience)
        except UcError as e:
            if m.outside is None:
                m.flush()
                return Run("fault", calls, m.writes, str(e).split(" (")[0].lower() + stop_place(m, entry) + guessed_results(calls, cfg))
        m.flush()
        if m.outside is None:
            return Run("limit", calls, m.writes, "no call and no end in %d instructions%s (`limit` in the cfg)%s" % (
                cfg.get("limit", 60000) * patience, stop_place(m, entry), guessed_results(calls, cfg)))
        if len(calls) > cfg.get("maxcalls", 300) * patience:
            return Run("limit", calls, m.writes, "more than %d calls (`maxcalls` in the cfg)%s" % (cfg.get("maxcalls", 300) * patience, guessed_results(calls, cfg)))
        if time.time() - started > 10 * patience:
            return Run("limit", calls, m.writes, "more than %d seconds%s" % (10 * patience, guessed_results(calls, cfg)))
        a = m.outside
        if a == RET:
            break
        sp = u.reg_read(ux.UC_X86_REG_RSP)
        back = m.q(sp)
        if OBJ <= a < OBJ + OSZ * NOBJ:
            key, (kind, sizes), known = "a function pointer", ("ptr", []), False
        elif VCODE <= a < VCODE + 0x100000:
            slot = (a - VCODE) % 0x1000 // 8
            key, known = "slot%03x" % slot, slot in cfg.get("slots", {})
            kind, sizes = cfg.get("slots", {}).get(slot, ("ptr", [8]))
        else:
            key = m.called(a)
            if key is None or key in KEEP_REGISTERS:
                u.reg_write(ux.UC_X86_REG_RSP, sp + 8)
                pc = back
                continue
            sig = case.sigs.get(key) or case.sigs.get(a) or IMPORTS.get(key, (None,))[0]                # a may only jump to key
            known = sig is not None
            kind, sizes = sig or ("ptr", [])
        name = (m.source.name_of.get(key) or "sub_%x" % key) if isinstance(key, int) else key
        args = [argument(i, w, sp) for i, w in enumerate(sizes)]
        pointers = [(i, argument(i, 8, sp)) for i in ([i for i, w in enumerate(sizes) if w == 8] if known else range(4))]
        pointers = [(i, v) for i, v in pointers if sp + 0x28 <= v < STK + STKSZ - 0x1000 and v % 4 == 0]
        pure, ignored = key in PURE, key in NO_EFFECT or key in cfg.get("ignore", ())
        try:
            shown = tuple(case.plain(x) if w == 8 else x for x, w in zip(args, sizes))
        except UcError:
            return Run("fault", calls, m.writes, "a text passed to %s can't be read" % name)
        registers = None if known else tuple(readable(case, u.reg_read(r)) for r in ireg)
        if key in cfg.get("observe", {}):
            shown += tuple(cfg["observe"][key](case, *args))
        for k in cfg.get("deref", {}).get(key, ()):                                     # short for an observe: the 8 bytes argument k points at
            shown += (case.plain(m.q(args[k])),)
        if not pure and not ignored:
            calls.append(Call(name, key, shown, m.new, registers, {i: points_at(m, case, v) for i, v in pointers}))
            m.now += 1
            m.new = {}
            count[key] = count.get(key, 0) + 1
        if key in NO_RETURN:
            return Run("ok", calls, m.writes, None)
        model = cfg.get("models", {}).get(key) or MODELS.get(key) or IMPORTS.get(key, (None, None))[1]
        result = None
        if model:
            try:
                result = model(case, *args)
            except UcError:
                return Run("fault", calls, m.writes, "a bad pointer passed to %s" % name)
        elif not pure and not ignored:
            for i, v in pointers:                 # an uninitialised local passed by address is a result: it gets one, the same on every side
                h = random.Random(mix(case.seed, name, i, count.get(key, 0), "fill"))
                values = [case.value(h, (25, 10, 40, 25)) for _ in range(16)]
                for k in range(0, 0x80, 4):
                    if any(v + k + z in m.stack for z in range(4)) or top <= v + k < top + 8 or v + k >= top + 0x28:         # our own arguments are set
                        break
                    u.mem_write(v + k, struct.pack("<I", values[k // 8] >> 8 * (k % 8) & 0xFFFFFFFF))
                    m.stack.update(dict.fromkeys(range(v + k, v + k + 4), m.now))
        if result is None:
            h = random.Random(mix(case.seed, name, shown, 0 if pure else count.get(key, 0)))
            result = {"ptr": OBJ + OSZ * h.randrange(1, NOBJ) if h.random() < .75 else 0, "int": h.choice([0, 1, 2, 3, 5, 0xFFFFFFFF]), "short": h.choice([0, 1, 1, 2, 3]),
                      "bool": h.randrange(2)}.get(kind, 0x5A5A5A5A5A5A5A5A)
            if kind in ("float", "double"):
                result = h.choice([0.0, 1.0, h.uniform(-9, 9)])
        if kind == "bool":
            result = int(result) & 0xFF | 0x5A5A5A00                                    # only the low byte counts
        for r in ireg + [ux.UC_X86_REG_R10, ux.UC_X86_REG_R11]:
            u.reg_write(r, 0xBAD0BAD0BAD0BAD0)
        for i in range(6):
            u.reg_write(ux.UC_X86_REG_XMM0 + i, 0x7FC000027FC000027FC000027FC00002)
        if kind in ("float", "double"):
            u.reg_write(ux.UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", result))[0] if kind == "double" else struct.unpack("<I", struct.pack("<f", result))[0])
            result = 0xBAD
        u.reg_write(ux.UC_X86_REG_RAX, int(result) & M64)
        u.reg_write(ux.UC_X86_REG_RSP, sp + 8)
        pc = back
    rax, xmm = u.reg_read(ux.UC_X86_REG_RAX), u.reg_read(ux.UC_X86_REG_XMM0)
    if returns == "float":
        value = struct.unpack("<f", struct.pack("<I", xmm & 0xFFFFFFFF))[0]
    elif returns == "double":
        value = struct.unpack("<d", struct.pack("<Q", xmm & M64))[0]
    elif returns == "ptr":
        value = readable(case, rax)
    else:
        value = None if returns == "void" else rax & {"int": 0xFFFFFFFF, "short": 0xFFFF, "bool": 0xFF}[returns]
    return Run("ok", calls, m.writes, value)


def readable(case, v):
    try:
        return case.plain(v)
    except UcError:
        return v


# ------------------------------------------------------------------------------------------------ the comparison

def near(x, y):
    return x == y or (x != x and y != y) or abs(x - y) <= 2e-5 * max(abs(x), abs(y)) + 1e-6


def near4(a, b):
    """four bytes as floats that differ only in the last bits"""
    x, y = struct.unpack("<f", bytes(a))[0], struct.unpack("<f", bytes(b))[0]
    return 1e-30 < abs(x) < 1e30 and near(x, y)


def same_value(a, b):
    """a from the original, b ours. Where the original has set only the low bytes and the rest is our filler, only those count."""
    if a == b or b == OWN_DATA and isinstance(a, int) and IB <= a < OURS["new"] or b == OWN_DATA and a == "text ''":
        return True
    if isinstance(a, float) and isinstance(b, float):
        return near(a, b)
    if not (isinstance(a, int) and isinstance(b, int)):
        return False
    full = 4 if a < 1 << 32 and b < 1 << 32 else 8
    return any((a ^ filler) & ((1 << 8 * full) - 1) < 1 << 8 * n and (a ^ b) % (1 << 8 * n) == 0
               for filler in (0xBAD0BAD0BAD0BAD0, 0xDEADBEEFDEADBEEF, 0x5A5A5A5A5A5A5A5A) for n in (0, 1, 2, 4) if n < full)


def same_values(x, y):
    return len(x) == len(y) and all(map(same_value, x, y))


def show(v):
    return hex(v) if isinstance(v, int) else "%g" % v if isinstance(v, float) else str(v)


def where(a):
    if OBJ <= a < OBJ + OSZ * NOBJ:
        return "object %d +%x" % ((a - OBJ) // OSZ, (a - OBJ) % OSZ)
    kind = "allocated memory" if HEAP <= a < HEAP + HEAPSZ else "the exe's data at" if a < OURS["new"] else "the thread's data at" if TEB <= a < TEB + 0x10000 else "address"
    return "%s %x" % (kind, a)


class Pair:
    """two runs of the same case"""
    def __init__(self, m, a, b, before, skipped, names):
        self.m, self.a, self.b, self.before, self.skipped, self.names = m, a, b, before, skipped, names       # before: what stood in memory before

    def memory(self, x, y, places):
        """the places where two states of memory differ, in groups of four bytes"""
        def byte(w, k):
            return w[k] if k in w else self.before.get(k, 0)

        out = []
        for k in sorted({k & ~3 for k in places if byte(x, k) != byte(y, k) and k not in self.skipped}):
            p, q = ([byte(w, k + i) for i in range(4)] for w in (x, y))
            if all(k + i in x and k + i in y for i in range(4)) and near4(p, q):
                continue
            e = k & ~7
            p, q = (struct.unpack("<Q", bytes(byte(w, e + i) for i in range(8)))[0] for w in (x, y))
            if any(OURS["new"] <= v < STUB for v in (p, q)):                           # a pointer to a text: what it says counts
                try:
                    t = self.m.cstr(q)
                    if self.m.cstr(p) == t or not is_text(t) and OURS["new"] <= q < STUB and IB <= p < OURS["new"]:
                        continue
                except UcError:
                    pass
            out.append((e, p, q))
        return out

    def say_memory(self, d):
        e, p, q = d[0]
        more = " (and %d more places)" % (len(d) - 1) if len(d) > 1 else ""
        return "%s: %s %s, %s %s%s" % (where(e), self.names[0], show(p), self.names[1], show(q), more)

    def difference(self):
        """the first one, in words; None if there is none"""
        a, b = self.a, self.b
        n = min(len(a.calls), len(b.calls))
        s, t = {}, {}
        for i in range(n):
            x, y = a.calls[i], b.calls[i]
            if x.name != y.name or not same_values(x.args, y.args):
                say = ["%s(%s)" % (c.name, ", ".join(map(show, c.args))) for c in (x, y)]
                return "call %d: %s calls %s, %s calls %s" % (i + 1, self.names[0], say[0], self.names[1], say[1])
            s.update(x.writes)
            t.update(y.writes)
            d = self.memory(s, t, x.writes.keys() | y.writes.keys())
            if d:
                return "memory before call %d, %s: %s" % (i + 1, x.name, self.say_memory(d))
        if "limit" in (a.end, b.end):
            return None if a.end == b.end else "%s does not end" % self.names[a.end != "limit"]
        if len(a.calls) != len(b.calls):
            more = a if len(a.calls) > n else b
            return "%s makes %d calls, %s %d; the next one is %s" % (self.names[0], len(a.calls), self.names[1], len(b.calls), more.calls[n].name)
        if a.end != b.end:
            good, bad = (0, b) if b.end == "fault" else (1, a)
            return "%s ends normally, %s stops: %s" % (self.names[good], self.names[1 - good], bad.result)
        d = self.memory(a.writes, b.writes, a.writes.keys() | b.writes.keys())
        if d:
            return "memory at the end: " + self.say_memory(d)
        if a.end == "ok" and not same_value(a.result, b.result):
            return "the result: %s %s, %s %s" % (self.names[0], show(a.result), self.names[1], show(b.result))
        return None


# ------------------------------------------------------------------------------------------------ what a called function reads through a pointer

FAMILY = {}
for n, l in dict(rax="eax ax al", rcx="ecx cx cl", rdx="edx dx dl", rbx="ebx bx bl", rsi="esi si sil", rdi="edi di dil", rbp="ebp bp bpl", rsp="esp sp spl").items():
    FAMILY.update({x: n for x in [n] + l.split()})
for n in range(8, 16):
    FAMILY.update({"r%d%s" % (n, s): "r%d" % n for s in ("", "d", "w", "b")})
VOLATILE = ("rax", "rcx", "rdx", "r8", "r9", "r10", "r11")
UNSET = {0xDEADBEEF, 0xBAD0BAD0, 0x7FC00001, 0x7FC00002, 0xB5B5B5B5}


class Reader:
    def __init__(self, exe, sizes):
        self.exe, self.sizes = exe, sizes
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.md.detail = True

    @functools.lru_cache(None)
    def reads(self, va, reg, depth):
        """{(offset, size)} that the original function reads through the pointer in a register; with None where the pointer goes on to a place that
        can't be followed"""
        b = self.exe.read(va, 6)
        if b[:1] == b"\xe9":
            return self.reads(va + 5 + int.from_bytes(b[1:5], "little", signed=True), reg, depth)
        out, held = set() if va in self.sizes else {None}, {reg: 0}
        for ins in self.md.disasm(self.exe.read(va, self.sizes.get(va, 0)), va):
            ops, op = ins.operands, ins.mnemonic
            for i, o in enumerate(ops):
                if o.type == x86.X86_OP_MEM and o.mem.base and op != "lea":
                    r = FAMILY.get(ins.reg_name(o.mem.base))
                    if r in held and o.mem.index:
                        out.add(None)
                    elif r in held and not (i == 0 and op.startswith(("mov", "set"))):
                        out.add((held[r] + o.mem.disp, o.size))
                    if i == 0 and len(ops) > 1 and ops[1].type == x86.X86_OP_REG and FAMILY.get(ins.reg_name(ops[1].reg)) in held and r not in ("rsp", "rbp"):
                        out.add(None)             # it keeps the pointer somewhere
            if op == "call":
                for q in ("rcx", "rdx", "r8", "r9"):
                    if q in held:
                        deeper = self.reads(ops[0].imm, q, depth - 1) if ops[0].type == x86.X86_OP_IMM and depth else {None}
                        out |= {r and (r[0] + held[q], r[1]) for r in deeper}
                for q in VOLATILE:
                    held.pop(q, None)
                continue
            if op in ("cmp", "test", "push") or not ops or ops[0].type != x86.X86_OP_REG:
                continue
            to, new = FAMILY.get(ins.reg_name(ops[0].reg)), None
            if op == "mov" and ops[1].type == x86.X86_OP_REG and ops[0].size == 8:
                new = held.get(FAMILY.get(ins.reg_name(ops[1].reg)))
            elif op == "lea" and ops[1].mem.base and not ops[1].mem.index:
                q = held.get(FAMILY.get(ins.reg_name(ops[1].mem.base)))
                new = None if q is None else q + ops[1].mem.disp
            elif op == "add" and to in held and ops[1].type == x86.X86_OP_IMM:
                new = held[to] + ops[1].imm
            held.pop(to, None)
            if new is not None:
                held[to] = new
        return frozenset(out)

    def local_difference(self, x, y, i):
        """(offset, the original's value, ours): the first thing the called function reads from the local passed as argument i, where both sides
        have written and it is not the same; None if there is none"""
        p, q = x.locals[i], y.locals.get(i)
        if i > 3 or q is None or not isinstance(x.key, int) or x.key in MODELS:
            return None
        for off, size in sorted(filter(None, self.reads(x.key, INT[i].lower(), 3))):
            if off < 0 or off + size > min(len(p), len(q)):
                continue
            a, b = p[off:off + size], q[off:off + size]
            if None in a or None in b or a == b:
                continue
            if any(isinstance(v, str) for v in a + b):                                  # pointers and texts: only as a whole
                if size == 8 and off % 8 == 0:
                    v, w = (z[0] if isinstance(z[0], str) else int.from_bytes(bytes(z), "little") for z in (a, b))
                    if not same_value(v, w):
                        return off, v, w
                continue
            for k in range(0, size, 4):
                c, d = a[k:k + 4], b[k:k + 4]
                v, w = (int.from_bytes(bytes(z), "little") for z in (c, d))
                if v != w and not {v, w} & UNSET and not (len(c) == 4 and near4(c, d)):
                    return off + k, v, w
        return None


def start_difference(x, y, i):
    """(the original's value, ours) if the local passed as argument i starts differently. Its first bytes belong to it for sure, whatever comes after."""
    p, q = x.locals[i][:8], y.locals.get(i, [])[:8]
    for n in (8, 4):
        a, b = p[:n], q[:n]
        if len(a) < n or len(b) < n or None in a or None in b:
            continue
        v, w = (z[0] if isinstance(z[0], str) else int.from_bytes(bytes(z), "little") for z in (a, b))
        if same_value(v, w) or not isinstance(v, str) and not isinstance(w, str) and near4(a[:4], b[:4]):
            return None
        if any(isinstance(z, int) and z & 0xFFFFFFFF in UNSET for z in (v, w)):
            return None
        return v, w
    return None


# ------------------------------------------------------------------------------------------------ one function

def made_up(sizes):
    """arguments by size: objects, now and then null or a small number; small numbers; flags"""
    def args(c):
        r, out, pool = c.rng, [], list(range(1, NOBJ))
        r.shuffle(pool)
        for i, w in enumerate(sizes):
            if w == 8:
                k = r.random()
                out.append(OBJ + OSZ * pool[i] if k < (.97 if i == 0 else .8) else 0 if k < .98 else r.randrange(0, 9))
            elif w == 1:
                out.append(r.choice([0, 1, 1, 2, 255]) | 0xABCDEF00)                    # the upper bytes are garbage in real calls too
            elif w == 2:
                out.append(r.choice([0, 1, 2, 3, 7, 0xFFFF]) | 0xABCD0000)
            elif w == 4:
                out.append(r.choice([0, 1, 2, 3, 4, 5, 8, 16, 0xFFFFFFFF, r.randrange(1 << 32)]) | 0xABCDEF0100000000)
            else:
                out.append(r.choice([0.0, 1.0, -1.0, r.uniform(-5, 5), r.uniform(-500, 500)]))
        return out
    return args


def instructions(md, data, at, tables=()):
    """[(address, mnemonic, operands)] up to the function's switch tables"""
    out, end = [], M64
    for ins in md.disasm(data, at):
        if ins.address in tables or ins.address >= end:
            break
        for o in ins.operands:
            if o.type == x86.X86_OP_MEM and o.mem.base and o.mem.index and at <= IB + o.mem.disp < at + len(data):
                end = min(end, IB + o.mem.disp)
        if ins.mnemonic not in ("int3", "nop"):
            out.append((ins.address, ins.mnemonic, ins.op_str))
    return out


def our_code(md, obj, entry):
    """the function's instructions and those of the helpers without an address that it calls"""
    def section(a):
        return next((c for c in obj.code if c[0] <= a < c[0] + c[1]), None)

    blocks, todo, seen, out = dict(obj.mem), [section(entry)], set(), []
    while todo:
        c = todo.pop()
        if c is None or c in seen:
            continue
        seen.add(c)
        for i in instructions(md, blocks[c[0]], c[0], obj.tables):
            out.append(i)
            if i[1] in ("call", "jmp") and re.fullmatch(r"0x[0-9a-f]+", i[2]):
                todo.append(section(int(i[2], 16)))
    return out


class Tester:
    def __init__(self, a):
        self.a = a
        self.exe = Exe(a.exe)
        self.source = Source(os.path.abspath(a.skyre))
        self.units = self.source.units()
        self.sizes = {va: int(r["size"] or 0) for va, r in self.units.items()}
        self.env = toolset()
        self.machine = Machine(self.exe, self.source, self.sizes)
        self.reader = Reader(self.exe, self.sizes)
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.md.detail = True
        self.cfg = {}
        for p in a.cfg:
            if not os.path.exists(p):
                raise NotTested("%s not found" % p)
            spec = importlib.util.spec_from_file_location("emu_cfg", p)
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            self.cfg.update(module.build(types.SimpleNamespace(OBJ=OBJ, OSZ=OSZ, NOBJ=NOBJ, TLS=TLS)))

    def sides(self, va, tmp):
        """{side: (source, file)}: ours, and with --old the version of the git ref"""
        unit = self.units.get(va)
        if unit is None:
            raise NotTested("not the start of a function (see units/units.csv)")
        rel = unit["source"]
        if not rel.endswith(".cpp"):
            raise NotTested("it has no C++ source")
        out = {"new": (self.source, rel)}
        if self.a.old:
            folder = os.path.join(tmp, "old")
            old = checkout(self.source, self.a.old, [], folder)
            was = old.units().get(va)
            if was is None or not was["source"].endswith(".cpp"):
                raise NotTested("%s has no source for it" % self.a.old)
            checkout(self.source, self.a.old, [os.path.dirname(was["source"])], folder)
            out["old"] = old, was["source"]
        return out

    def test(self, va, tmp):
        a, m = self.a, self.machine
        cfg = dict(self.cfg.get(va) or {})
        inline = tuple(cfg.get("inline", ()))
        sides, objs, sigs, variables = self.sides(va, tmp), {}, dict(SIGNATURES), set()
        for side, (source, rel) in sides.items():
            path = os.path.join(tmp, side + ".obj")
            compile_file(self.env, source, rel, path)
            objs[side] = Obj(path, OURS[side], source, m, inline, va)
            m.load(objs[side])
            text = text_of(os.path.join(source.root, *rel.split("/")))
            for k, v in list(source.declarations(text).items()) + list(source.sigs.items()):
                sigs.setdefault(k, v)
            words = set(re.findall(r"\w+", text))
            variables |= {int(w[4:], 16) for w in words if re.fullmatch(r"DAT_14[0-9a-fA-F]{7}", w)} | {source.globals[w] for w in words & set(source.globals)}
        source, rel = sides["new"]
        own = source.own_signature(text_of(os.path.join(source.root, *rel.split("/"))), va) or sigs.get(va)
        if own is None and not {"args", "ret"} <= set(cfg):
            raise NotTested("no signature found: give args and ret in a --cfg file")
        sigs.update(cfg.get("sigs", {}))
        if own:
            sigs[va] = own
            cfg.setdefault("args", made_up(own[1]))
        returns = cfg.get("ret") or own[0]
        variables = sorted(v for v in variables if self.exe.is_writable(v) and v not in cfg.get("constant", ()))
        variables = {v: min(8, w - v) for v, w in zip(variables, variables[1:] + [M64])}
        parts = [(v, v + self.sizes[v]) for v in (va,) + inline]
        entry = {"original": va, **{s: o.entry(va) for s, o in objs.items()}}

        for v, end in parts:                      # with what belongs to a function, but stands behind it
            i = bisect.bisect_right(m.sorted, v)
            end = m.sorted[i] if i < len(m.sorted) else end
            m.stop_the_clock(v, self.exe.read(v, end - v))
        m.u.ctl_flush_tb()
        m.reached, m.pieces = set(), set()
        m.stopped = set().union(*(cfg.get(k, ()) for k in ("sigs", "models", "observe", "ignore")), {va}, MODELS, NO_EFFECT)     # never run these, tiny or not
        started, names = time.time(), {"new": ("the original", "ours"), "old": ("the original", "the old version")}
        result = {s: dict(equal=0, early=0, different=0, first=None, locals={}, starts={}, registers={}) for s in objs}
        early = None
        for i in range(a.cases):
            runs, before, skipped = {}, {}, set()

            def go(side, patience):
                case = Case(m, cfg, sigs, a.seed * 100000 + i, variables)
                runs[side] = run(m, case, entry[side], parts if side == "original" else parts[1:], returns, patience)
                skipped.update(case.skipped)
                for k, v in m.journal.items():
                    before.setdefault(k, v)
                m.undo()

            for side in entry:
                go(side, 1)
            if len({r.end == "limit" for r in runs.values()}) == 2:                      # one of them just before its end? It gets more time
                for side in [s for s, r in runs.items() if r.end == "limit"]:
                    go(side, 10)
            x = runs["original"]
            for side in objs:
                y, r = runs[side], result[side]
                d = Pair(m, x, y, before, skipped, names[side]).difference()
                if d:
                    r["different"] += 1
                    r["first"] = r["first"] or (i, d)
                    continue
                if x.end == "ok":
                    r["equal"] += 1
                else:
                    r["early"] += 1
                    early = early or (i, x)
                self.look_closer(i, x, y, r)
        return self.report(va, rel, objs["new"], entry["new"], parts, result, early, time.time() - started)

    def look_closer(self, i, x, y, r):
        """counts what Pair doesn't look at: locals passed by address, and registers where no signature is known"""
        for p, q in zip(x.calls, y.calls):
            for arg in p.locals:
                g = r["locals"].setdefault((p.name, arg), [0, 0, None])
                g[0] += 1
                d = self.reader.local_difference(p, q, arg)
                if d:
                    g[1] += 1
                    g[2] = g[2] or (i,) + d
                g = r["starts"].setdefault((p.name, arg), [0, 0, None])
                g[0] += 1
                followed = isinstance(p.key, int) and arg < 4 and None not in self.reader.reads(p.key, INT[arg].lower(), 3)
                d = None if d or followed else start_difference(p, q, arg)
                if d:
                    g[1] += 1
                    g[2] = g[2] or (i,) + d
            if p.registers and q.registers:
                for k in range(1 if p.name.startswith("slot") else 0, 4):
                    g = r["registers"].setdefault((p.name, INT[k].lower()), [0, 0, None])
                    g[0] += 1
                    if p.registers[k] != q.registers[k]:
                        g[1] += 1
                        g[2] = g[2] or (i, p.registers[k], q.registers[k])

    def report(self, va, rel, obj, entry, parts, result, early, seconds):
        a = self.a
        print("%x  %s  %s" % (va, self.source.name_of.get(va, ""), rel))
        for side, r in result.items():
            who, label = ("ours", "ours") if side == "new" else ("the old version", "the version of " + a.old)
            remarks = []
            for (name, arg), (n, k, first) in sorted(r["locals"].items()):
                if not k:
                    continue
                say = "%s reads +%x of the local passed as argument %d: the original has %s there, %s %s (%d of %d calls)" % (
                    name, first[1], arg + 1, show(first[2]), who, show(first[3]), k, n)
                if 2 * k > n:                     # now and then: more likely a place that the original has not set either
                    r["different"] += 1
                    r["first"] = r["first"] or (first[0], say)
                else:
                    remarks.append(say + ", first in case %d" % first[0])
            for (name, arg), (n, k, first) in sorted(r["starts"].items()):
                if 2 * k > n and not r["locals"][name, arg][1]:
                    remarks.append("%s gets a local as argument %d that starts with %s in the original and with %s here (%d of %d calls). It could not be told whether "
                                   "it reads that: see that the right thing is in it" % (name, arg + 1, show(first[1]), show(first[2]), k, n))
            for (name, reg), (n, k, first) in sorted(r["registers"].items()):
                junk = [isinstance(v, int) and (v >> 32 in (0xBAD0BAD0, 0xDEADBEEF) or v >> 48 == 0x5A5A) for v in (first or (0, 0, 0))[1:]]
                if k and not junk[0]:
                    remarks.append("%s, no signature known: %s differs in %d of %d calls, the original %s, here %s%s" % (
                        name, reg, k, n, show(first[1]), show(first[2]), ". Is an argument missing?" if junk[1] else ""))
            r["word"] = "different" if r["different"] else "equal" if r["equal"] > r["early"] else "not tested"
            tail = ", %d stopped early on both sides" % r["early"] if r["early"] else ""
            print("  %-10s %s: the same in %d of %d cases%s" % (r["word"].upper(), label, r["equal"], a.cases, tail))
            if r["first"]:
                print("    first difference, case %d: %s" % r["first"])
            for x in remarks[:a.show]:
                print("    look at: " + x)
        if early:
            print("    stopped early, first in case %d, after %d calls: %s. A --cfg file with better data tests what comes after" % (early[0], len(early[1].calls), early[1].result))
        reached = {x for s, n in self.machine.reached for x in range(s, s + n)}
        ours = our_code(self.md, obj, entry)
        original = [i for s, e in parts + sorted(self.machine.pieces) if s == va or any(x in reached for x in range(s, e)) for i in instructions(self.md, self.exe.read(s, e - s), s)]
        count = [sum(i[0] in reached for i in l) for l in (original, ours)]
        print("  reached    %d of %d instructions of the original, %d of %d of ours (%.0f s)" % (count[0], len(original), count[1], len(ours), seconds))
        missed = [i for i in ours if i[0] not in reached]
        for i in missed[:a.show * 5]:
            print("    not reached in ours: %s %s" % i[1:])
        if len(missed) > a.show * 5:
            print("    .. and %d more (--show)" % (len(missed) - a.show * 5))
        sys.stdout.flush()
        return {"different": DIFFERENT, "equal": EQUAL}.get(result["new"]["word"], UNTESTED)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("function", nargs="+", help="its address in the original, like 140eec1a0")
    ap.add_argument("--exe", required=True, help="your SkyrimSE.exe (1.7.104)")
    ap.add_argument("--skyre", default=os.path.join(os.path.dirname(HERE), "skyre"), help="the SkyRE source checkout")
    ap.add_argument("--cases", type=int, default=100)
    ap.add_argument("--seed", type=int, default=1, help="another number makes other cases")
    ap.add_argument("--old", metavar="REF", help="also test the source of this git ref")
    ap.add_argument("--cfg", action="append", default=[], metavar="FILE", help="test data for single functions (can be given more than once)")
    ap.add_argument("--show", type=int, default=4, help="how much detail to print")
    a = ap.parse_args()
    try:
        vas = [int(x.lower().replace("sub_", ""), 16) for x in a.function]
        tester = Tester(a)
    except (NotTested, ValueError) as e:
        print("emu: %s" % e, file=sys.stderr)
        return UNTESTED
    status = []
    for va in vas:
        tmp = tempfile.mkdtemp(prefix="skyre_emu_")
        try:
            status.append(tester.test(va, tmp))
        except NotTested as e:
            print("%x\n  NOT TESTED %s" % (va, e))
            status.append(UNTESTED)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    return DIFFERENT if DIFFERENT in status else UNTESTED if UNTESTED in status else EQUAL


if __name__ == "__main__":
    sys.exit(main())
