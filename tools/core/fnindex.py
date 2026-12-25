#!/usr/bin/env python3
"""fnindex.py -- find a retail function's source by its address, in one-function files AND class files (OUR tool,
GPL-3.0-or-later). The one place tools ask "where is sub_<va>?" since the class-file refactor (docs/decomp/naming.md
"Class files", docs/decomp/class-files.md).

Two source forms exist side by side:
  one-function file   decomp/src/<area>/.../<Class>/sub_<va>.cpp      `extern "C" ... sub_<va>(...) { ... }`
  class file          decomp/src/<area>/.../<Class>/<Class>.cpp       many methods, each introduced by a tag line and
                                                                       carrying its identity marker:
      // sub_14031fd40  name: BGSListForm::ClearData  // src: COMMONLIB (vtable slot 0x5)
      void BGSListForm::ClearData() {
          SKD_FN(14031fd40);
          ...
  SKD_FN (decomp/include/shards/skd.h) emits `/alternatename:sub_<va>=<the method's decorated name>` into the object:
  callers keep linking against sub_<va>; build.py rewrites the map so the method is listed as sub_<va> again.

Library use (python -I is fine, no third-party modules):
  import fnindex
  fnindex.functions_in(path)      -> [Fn(va, path, start, end, name, src, kind)]   (both forms)
  fnindex.iter_functions()        -> every Fn under decomp/src (generated/stubs/host/api_runs/initdata/samples skipped)
  fnindex.locate(va)              -> path of the file that defines sub_<va> (layout.csv folder first), or None
  fnindex.function_text(fn)       -> text a one-function tool can analyse: the file's preamble + this function only,
                                     with the definition rewritten to the `extern "C" ... sub_<va>(T* self, ...)` form
  fnindex.obj_aliases(obj)        -> {va: decorated symbol} from an object's /alternatename directives
  fnindex.obj_symbol(obj, va)     -> the symbol that holds sub_<va>'s code in that object
  fnindex.map_aliases(objs)       -> {decorated: "sub_<va>"} over many objects
  fnindex.normalize_map(map, al)  -> rewrite a linker map so every aliased method reads sub_<va> (build.py does this)
  (tool conversion helpers, 2026-11-23)
  fnindex.iter_units(vas=None, skip_dirs=...)  -> (va, path, Fn) per function; iter_texts(...) -> (va, path, text)
  fnindex.fn_map(...)             -> {va: Fn}, the `src[va] = path` map tools build by walking the tree
  fnindex.unit_text(fn_or_path)   -> text in one-function form (a path string is read as a file)
  fnindex.fn_of(va) / text_of(va) -> the Fn / text of sub_<va> in its layout.csv folder (no whole-tree fallback)
  fnindex.locate_fn(va)           -> like locate, but the Fn
  fnindex.flat_read(path) / flat_lines(path) -> a file read in one-function form (class file via flat_text)
  fnindex.sym_for(path, obj, va)  -> the symbol of sub_<va> in the object compiled from `path` (cached aliases)
  fnindex.obj_path(path) / obj_of(va) -> decomp/build object of a source file / (object, symbol) of a function

CLI:
  python -I tools/decomp/fnindex.py locate 0x14031fd40 [...]
  python -I tools/decomp/fnindex.py list <file.cpp>            # the functions a file defines
  python -I tools/decomp/fnindex.py classfiles                 # every class file and its method count
  python -I tools/decomp/fnindex.py check <file.cpp> [...]     # class-file rules: one tag line + one SKD_FN per method,
                                                               # same address in both, no address defined twice
"""
import collections, csv, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "decomp", "src")
LAYOUT = os.path.join(ROOT, "analysis", "restructure", "layout.csv")
SKIP_TOP = ("generated", "api_runs", "stubs", "host", "initdata", "samples")

SUBFILE = re.compile(r"^sub_([0-9a-f]+)\.cpp$")
TAGLINE = re.compile(r"^//\s*sub_([0-9a-f]+)\s+name:\s*(.*?)\s*(?://\s*src:\s*(.*?))?\s*$", re.M)
MARK = re.compile(r"\bSKD_FN\(\s*(?:0x)?([0-9a-fA-F]+)\s*\)")
NAMELINE = re.compile(r"^//\s*name:\s*(.*?)\s*(?://\s*src:\s*(.*?))?\s*$", re.M)

Fn = collections.namedtuple("Fn", "va path start end name src kind")   # kind: "file" | "method"


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def fn_end(text, pos):
    """index just past the `}` closing the body whose `{` is at text[pos-1] (strings, chars, comments skipped)"""
    depth, i, n = 1, pos, len(text)
    while i < n:
        c = text[i]
        if c == "/" and text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif c == "/" and text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            i = j
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return n


def is_class_file(path, text=None):
    if SUBFILE.match(os.path.basename(path)):
        return False
    text = read(path) if text is None else text
    return "SKD_FN(" in text


def functions_in(path, text=None):
    """every retail function the file defines, in file order"""
    text = read(path) if text is None else text
    m = SUBFILE.match(os.path.basename(path))
    if m:
        va = int(m.group(1), 16)
        nm = NAMELINE.search(text[:2000])
        d = re.search(r"\bsub_%x\s*\([^;{]*\)\s*(?:noexcept\s*)?\{" % va, text)
        start, end = (d.start(), fn_end(text, d.end())) if d else (0, len(text))
        return [Fn(va, path, start, end, nm.group(1) if nm else "", (nm.group(2) or "") if nm else "", "file")]
    if "SKD_FN(" not in text:
        return []
    out = []
    for t in TAGLINE.finditer(text):
        va = int(t.group(1), 16)
        s = SIG.search(text, t.end())                   # the definition line (a comment line may hold a `{`)
        b = s.end() - 1 if s else text.find("{", t.end())
        if b < 0:
            continue
        end = fn_end(text, b + 1)
        out.append(Fn(va, path, t.start(), end, t.group(2), t.group(3) or "", "method"))
    return out


def iter_files(root=SRC, skip=SKIP_TOP):
    for top in sorted(os.listdir(root)):
        full = os.path.join(root, top)
        if top in skip or not os.path.isdir(full):
            continue
        for dp, dns, fns in os.walk(full):
            dns[:] = [d for d in dns if d != "_w"]
            for f in fns:
                if f.endswith(".cpp"):
                    yield os.path.join(dp, f)


def iter_functions(root=SRC, skip=SKIP_TOP):
    """every Fn in the tree. One-function files are yielded without reading them unless they are class files."""
    for p in iter_files(root, skip):
        m = SUBFILE.match(os.path.basename(p))
        if m:
            yield Fn(int(m.group(1), 16), p, 0, -1, None, None, "file")
            continue
        try:
            text = read(p)
        except OSError:
            continue
        for fn in functions_in(p, text):
            yield fn


_LAYOUT = {}


def layout():
    if not _LAYOUT and os.path.exists(LAYOUT):
        for r in csv.DictReader(open(LAYOUT, newline="")):
            try:
                _LAYOUT[int(r["va"], 16)] = r["path"]
            except (KeyError, ValueError):
                pass
    return _LAYOUT


def locate(va, deep=True):
    """path of the file defining sub_<va>: its layout.csv folder (one-function file, then that folder's class files),
    then (deep) the whole tree"""
    d = layout().get(va)
    if d:
        p = os.path.join(SRC, d, "sub_%x.cpp" % va)
        if os.path.exists(p):
            return p
        dd = os.path.join(SRC, d)
        if os.path.isdir(dd):
            for f in sorted(os.listdir(dd)):
                q = os.path.join(dd, f)
                if f.endswith(".cpp") and not SUBFILE.match(f):
                    try:
                        if any(fn.va == va for fn in functions_in(q)):
                            return q
                    except OSError:
                        pass
    if deep:
        for fn in iter_functions():
            if fn.va == va:
                return fn.path
    return None


def preamble(text):
    """a class file's lines before its first tag line (includes, externs, helpers)"""
    t = TAGLINE.search(text)
    return text[:t.start()] if t else text


# a method definition starts a line (comments above it mention `Class::Method (...)` too)
SIG = re.compile(r"(?m)^(?P<ret>[^\n;{}/]*?)\b(?P<cls>[A-Za-z_]\w*)::(?P<meth>~?[A-Za-z_]\w*)\s*\((?P<params>(?:[^{;/]|/\*(?:[^*]|\*(?!/))*\*/)*?)\)\s*"
                 r"(?P<const>const\s*)?(?P<nx>noexcept\s*)?\{")


def is_static(lead, ret):
    """a class-file method is static when its definition says so (`static` in the return part) or a comment line
    between its tag line and the definition is exactly `// static`. The word inside a description comment
    ("lazy-init static table") does not count."""
    return re.search(r"\bstatic\b", ret) is not None or re.search(r"(?m)^\s*//\s*static\s*$", lead) is not None


def function_text(fn, text=None):
    """source text of ONE function, for tools written for one-function files: a class file's preamble plus the method,
    its definition rewritten to `extern "C" <ret> sub_<va>(<Class>* self, <params>)` and `this` to `self`. Static methods
    (tag `static`) keep their parameter list."""
    text = read(fn.path) if text is None else text
    if fn.kind == "file":
        return text
    body = text[fn.start:fn.end]
    m = SIG.search(body)
    if not m:
        return preamble(text) + body
    ret = re.sub(r"\b(static|virtual|inline)\b", "", m.group("ret")).strip() or "void"
    params = m.group("params").strip()
    static = is_static(body[:m.start()], m.group("ret"))
    if not static:
        selfp = "%s%s* self" % ("const " if m.group("const") else "", m.group("cls"))
        params = selfp + (", " + params if params and params != "void" else "")
    head = 'extern "C" %s sub_%x(%s) {' % (ret, fn.va, params)
    rest = re.sub(r"\bthis\b", "self", body[m.end():])
    return preamble(text) + body[:m.start()] + head + rest


def flat_text(path, text=None):
    """a whole class file in one-function-file form: the preamble once, then every method as
    `extern "C" ret sub_<va>(Class* self, ...) { ... }` (for source audits that look for sub_<va> definitions)"""
    text = read(path) if text is None else text
    fns = functions_in(path, text)
    if not fns or fns[0].kind == "file":
        return text
    pre = preamble(text)
    out = text
    for fn in reversed(fns):                            # in place: helpers between methods stay, lines stay put
        out = out[:fn.start] + function_text(fn, text)[len(pre):] + out[fn.end:]
    return out


# ---------------------------------------------------------------------------------------------- objects and maps

ALT = re.compile(r"/alternatename:sub_([0-9a-f]+)=(\S+)", re.I)


def obj_directives(obj):
    """text of the object's .drectve section(s)"""
    with open(obj, "rb") as f:
        b = f.read()
    if b[:4] == b"\0\0\xff\xff":                       # /bigobj header
        nsec, symptr, nsym = struct.unpack_from("<III", b, 44)
        shdr = 56
    else:
        nsec, symptr, nsym = struct.unpack_from("<H", b, 2)[0], struct.unpack_from("<I", b, 8)[0], \
            struct.unpack_from("<I", b, 12)[0]
        shdr = 20
    out = []
    for i in range(nsec):
        o = shdr + 40 * i
        if b[o:o + 8].rstrip(b"\0") == b".drectve":
            size, raw = struct.unpack_from("<I", b, o + 16)[0], struct.unpack_from("<I", b, o + 20)[0]
            out.append(b[raw:raw + size].decode("latin1"))
    return " ".join(out)


def obj_aliases(obj):
    return {int(m.group(1), 16): m.group(2) for m in ALT.finditer(obj_directives(obj))}


def obj_symbol(obj, va):
    return obj_aliases(obj).get(va, "sub_%x" % va)


def map_aliases(objs):
    """{decorated name: "sub_<va>"} over the objects (unreadable ones skipped)"""
    out = {}
    for o in objs:
        try:
            for va, sym in obj_aliases(o).items():
                if sym != "sub_%x" % va:   # a self-alias (/alternatename:sub_X=sub_X, kept from an old file) is no method
                    out[sym] = "sub_%x" % va
        except (OSError, struct.error):
            pass
    return out


def function_names():
    """{name: "sub_<va>"} of the names our sources call free functions by (tools/decomp/fnnames.py: an `extern "C"` name the
    linker ties to sub_<va> through decomp/src/names/function_names.cpp)"""
    p = os.path.join(ROOT, "analysis", "names", "function_names.csv")
    if not os.path.exists(p):
        return {}
    import csv
    with open(p, encoding="utf-8") as f:
        return {r["ident"]: "sub_" + r["va"] for r in csv.DictReader(f)}


_METHOD_ALIASES = []


def method_aliases():
    """{decorated name: "sub_<va>"} of every class-file method of the tree (decomp/build objects): what a call written
    as a method call (methcall.py) is relocated against in ANY object. Read once per process (~2 s)."""
    if not _METHOD_ALIASES:
        _METHOD_ALIASES.append(dict(function_names(), **map_aliases(obj_path(p) for p in class_files())))
    return _METHOD_ALIASES[0]


def normalize_map(path, aliases):
    """rewrite the public-symbol lines of a link map: an aliased method's decorated name becomes sub_<va>, so every map
    reader (rva2sym, maprva, vcallarg/stackarg/tls audits, BOOT_* symbol options, calltrace, faults) keeps finding
    functions by address name. The decorated names are kept in <map>.aliases (va, symbol). Returns lines rewritten."""
    if not aliases or not os.path.exists(path):
        return 0
    lines = open(path, encoding="latin1").read().split("\n")
    # the linker already lists each alternate name (sub_<va>) next to the method's own line: the method's line is
    # then dropped; its unwind / pdata / EH-table lines ($unwind$<decorated> ...) are renamed
    have = set()
    for ln in lines:
        p = ln.split()
        if len(p) >= 3 and ":" in p[0] and p[1].startswith("sub_"):
            have.add((p[1], p[2]))
    pre = re.compile(r"^(\$[A-Za-z0-9]+\$(?:\d+\$)?)(.+)$")
    out, n = [], 0
    for ln in lines:
        p = ln.split()
        if len(p) >= 3 and ":" in p[0]:
            nm = p[1]
            if nm in aliases:
                n += 1
                if (aliases[nm], p[2]) in have:
                    continue
                ln = ln.replace(nm, aliases[nm], 1)
            else:
                m = pre.match(nm)
                if m and m.group(2) in aliases:
                    ln = ln.replace(nm, m.group(1) + aliases[m.group(2)], 1)
                    n += 1
        out.append(ln)
    lines = out
    if n:
        open(path, "w", encoding="latin1", newline="").write("\n".join(lines))
        with open(path + ".aliases", "w", newline="\n") as f:
            f.write("va,symbol\n")
            for sym, s in sorted(aliases.items(), key=lambda x: x[1]):
                f.write("0x%s,%s\n" % (s[4:], sym))
    return n


# ---------------------------------------------------------------------------------------------- names in class files

def class_files(root=SRC, skip=SKIP_TOP):
    """every class file (a .cpp not named sub_<va>.cpp that carries SKD_FN markers)"""
    for p in iter_files(root, skip):
        if not SUBFILE.match(os.path.basename(p)):
            try:
                if "SKD_FN(" in read(p):
                    yield p
            except OSError:
                pass


def tag_line_re(va):
    return re.compile(r"(?m)^//\s*sub_%x\s+name:\s*(.*?)\s*(?://\s*src:\s*(.*?))?\s*$" % va)


def set_tag_name(text, va, name, src):
    """text with the tag line of sub_<va> naming `name` with provenance `src` (`TAG (evidence)`), or None when the
    file has no tag line for va"""
    m = tag_line_re(va).search(text)
    if not m:
        return None
    line = "// sub_%x  name: %s%s" % (va, name, ("  // src: " + src) if src else "")
    if m.group(0).endswith("\r"):          # `\s*$` took the CR of a CRLF line: keep the file's line ending
        line += "\r"
    return text[:m.start()] + line + text[m.end():]


def tag_of(text, va):
    """(name, src) of sub_<va>'s tag line, or None"""
    m = tag_line_re(va).search(text)
    return (m.group(1), m.group(2) or "") if m else None


def rename_method(text, cls, old, new):
    """rename a method identifier in a class file: its definition `cls::old(` and member calls `old(` / `->old(` /
    `.old(` (word boundary). Used to take a strippable name out of the code again (fnvstrip)."""
    text = re.sub(r"\b%s::%s\s*\(" % (re.escape(cls), re.escape(old)), "%s::%s(" % (cls, new), text)
    return re.sub(r"(?<![\w:])%s\s*\(" % re.escape(old), new + "(", text)


# ---------------------------------------------------------------------------------------------- unit helpers
# (added 2026-11-23 for the tool conversion: tools that walk "every function's source" use these)

BUILD = os.path.join(ROOT, "decomp", "build")


def iter_units(root=SRC, skip=SKIP_TOP, vas=None, skip_dirs=("_w", "api_runs")):
    """yield (va, path, fn) for every retail function of the tree, one-function files AND class-file methods, in the
    order a sorted os.walk gives. `vas` (a set) limits the result; `fn.kind` tells the form. Use unit_text(fn) for
    the text a one-function tool analyses."""
    for fn in iter_functions(root, skip):
        if skip_dirs and any(("%s%s%s" % (os.sep, d, os.sep)) in fn.path for d in skip_dirs):
            continue
        if vas is not None and fn.va not in vas:
            continue
        yield fn.va, fn.path, fn


def unit_text(fn, text=None):
    """the text of one function in one-function-file form (a one-function file: the whole file; a method:
    function_text). `text` is the already-read file text, when the caller has it. A plain path string is read as a
    file."""
    if isinstance(fn, str):
        return read(fn) if text is None else text
    return function_text(fn, text)


def fn_map(root=SRC, skip=SKIP_TOP, vas=None, skip_dirs=("_w", "api_runs")):
    """{va: Fn}: the `src[va] = path` map tools build by walking the tree, one-function files and class-file methods.
    Read an entry with unit_text(fn); its file is fn.path."""
    return {va: fn for va, p, fn in iter_units(root, skip, vas, skip_dirs)}


def iter_texts(root=SRC, skip=SKIP_TOP, vas=None, skip_dirs=("_w", "api_runs")):
    """yield (va, path, text) per function, text in one-function-file form (unit_text); unreadable files skipped"""
    for va, p, fn in iter_units(root, skip, vas, skip_dirs):
        try:
            yield va, p, unit_text(fn)
        except OSError:
            continue


def locate_fn(va):
    """the Fn defining sub_<va> (one-function file or class-file method), or None"""
    p = locate(va)
    if not p:
        return None
    for fn in functions_in(p):
        if fn.va == va:
            return fn
    return None


def flat_read(path):
    """the file's text in one-function form: a one-function file as is, a class file through flat_text (every method as
    `extern "C" ret sub_<va>(Class* self, ...)`); for tools that regex a whole file for `sub_<va>` definitions"""
    text = read(path)
    if "SKD_FN(" in text and not SUBFILE.match(os.path.basename(path)):
        return flat_text(path, text)
    return text


def flat_lines(path):
    """flat_read as a line iterator (what `open(path)` gives): `for ln, line in enumerate(flat_lines(p), 1)`"""
    import io
    return io.StringIO(flat_read(path))


def file_units(path):
    """[(va, text)] of the functions a source file defines, each text in one-function form: a one-function file gives its
    one function (whole file text), a class file one entry per method (preamble + method as `extern "C" ... sub_<va>`).
    For per-file tools that took the VA from the file name (`sub_<va>.cpp`) and skipped every other file."""
    m = SUBFILE.match(os.path.basename(path))
    text = read(path)
    if m:
        return [(int(m.group(1), 16), text)]
    return [(fn.va, function_text(fn, text)) for fn in functions_in(path, text)]


def rel_units(root, rels, skip=("/_w/", "/generated/", "api_runs")):
    """(rel, va, text) over a list of repo-relative paths (e.g. `git ls-files decomp/src`): the `.cpp` files not matching
    `skip`, one entry per function (file_units). The per-file loop `for rel in files: m = re.search(sub_<va>.cpp$) ...`
    becomes `for rel, va, text in fnindex.rel_units(ROOT, files):`."""
    for rel in rels:
        if not rel.endswith(".cpp") or any(s in rel for s in skip):
            continue
        try:
            units = file_units(os.path.join(root, rel))
        except OSError:
            continue
        for va, text in units:
            yield rel, va, text


def file_vas(path):
    """VAs of the functions a source file defines (`sub_<va>.cpp` name, or the methods of a class file), else []"""
    m = SUBFILE.match(os.path.basename(path))
    if m:
        return [int(m.group(1), 16)]
    try:
        return [fn.va for fn in functions_in(path)]
    except OSError:
        return []


def fn_of(va):
    """the Fn defining sub_<va> in its layout.csv folder (one-function file or that folder's class file), or None. Cheap
    (no whole-tree fallback): the replacement for `os.path.join(SRC, layout[va], "sub_%x.cpp" % va)` + exists()."""
    p = locate(va, deep=False)
    if not p:
        return None
    for fn in functions_in(p):
        if fn.va == va:
            return fn
    return None


def text_of(va):
    """unit_text of sub_<va> (None when it has no source): the replacement for open(<layout path>/sub_<va>.cpp).read()"""
    fn = fn_of(va)
    if fn is None:
        return None
    try:
        return unit_text(fn)
    except OSError:
        return None


_ALIAS_CACHE = {}


def sym_for(path, obj, va):
    """the symbol of sub_<va>'s code in `obj` (compiled from source file `path`): `sub_<va>` for a one-function file
    (no object read), the method's decorated alias for a class file (aliases cached per object)"""
    if SUBFILE.match(os.path.basename(path or "")) or not obj:
        return "sub_%x" % va
    al = _ALIAS_CACHE.get(obj)
    if al is None:
        try:
            al = obj_aliases(obj)
        except (OSError, struct.error):
            al = {}
        _ALIAS_CACHE[obj] = al
    return al.get(va, "sub_%x" % va)


def obj_path(path):
    """decomp/build object a source file compiles to (build.py's stem rule)"""
    rel = os.path.relpath(path, SRC).replace(os.sep, "/")
    return os.path.join(BUILD, os.path.splitext(rel)[0].replace("/", "_").replace(".", "_") + ".obj")


def obj_of(va, path=None):
    """(object path, symbol) holding sub_<va>'s code in OUR build: the one-function object `<stem>.obj` / `sub_<va>`, or
    the class file's object and the decorated alias of the method. (None, None) when there is no source."""
    path = path or locate(va)
    if not path:
        return None, None
    o = obj_path(path)
    if SUBFILE.match(os.path.basename(path)) or not os.path.exists(o):
        return o, "sub_%x" % va
    try:
        return o, obj_symbol(o, va)
    except (OSError, struct.error):
        return o, "sub_%x" % va


# ---------------------------------------------------------------------------------------------- checks

def check(path):
    """class-file rule breaks of one file -> list of strings"""
    text = read(path)
    bad = []
    fns = functions_in(path, text)
    seen = set()
    for fn in fns:
        if fn.va in seen:
            bad.append("%s: sub_%x defined twice" % (path, fn.va))
        seen.add(fn.va)
        marks = [int(m.group(1), 16) for m in MARK.finditer(text, fn.start, fn.end)]
        if marks != [fn.va]:
            bad.append("%s: sub_%x: SKD_FN markers %s (want exactly SKD_FN(%x))" % (
                path, fn.va, ["%x" % x for x in marks], fn.va))
        if not fn.name:
            bad.append("%s: sub_%x: tag line without a name" % (path, fn.va))
        elif not fn.src and not re.fullmatch(r"sub_[0-9a-f]+", fn.name):
            bad.append("%s: sub_%x: name `%s` without `// src:` tag" % (path, fn.va, fn.name))
    stray = [int(m.group(1), 16) for m in MARK.finditer(text)]
    for va in stray:
        if va not in seen:
            bad.append("%s: SKD_FN(%x) outside a tagged method" % (path, va))
    return bad


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "locate":
        for a in args:
            print("%s %s" % (a, locate(int(a, 16)) or "NOT FOUND"))
    elif cmd == "list":
        for p in args:
            for fn in functions_in(p):
                print("0x%x  %-6s %s  [%s]" % (fn.va, fn.kind, fn.name, fn.src))
    elif cmd == "classfiles":
        c = collections.Counter(fn.path for fn in iter_functions() if fn.kind == "method")
        for p, n in sorted(c.items()):
            print("%4d  %s" % (n, os.path.relpath(p, ROOT)))
        print("class files: %d, methods: %d" % (len(c), sum(c.values())))
    elif cmd == "check":
        bad = [b for p in args for b in check(p)]
        print("\n".join(bad) or "OK")
        sys.exit(1 if bad else 0)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
