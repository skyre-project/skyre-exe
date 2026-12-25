#!/usr/bin/env python3
"""pe_report.py -- dependency-free PE32+ header/section dumper.

Phase-1 shell verification tool: prints the structural fields that the decomp
link must reproduce (image base, subsystem, section layout, DLL characteristics)
for a PE on disk, so the reconstructed SkyrimSE_decomp.exe can be diffed against
retail SkyrimSE.exe without a VS dev prompt or dumpbin.

    python -I decomp/tools/pe_report.py <file.exe> [--json out.json]
    python -I decomp/tools/pe_report.py a.exe b.exe   # side-by-side compare

Reads only the PE headers (a few KB), never the whole image. No third-party deps.
"""
import argparse
import json
import struct
import sys

SUBSYSTEM = {
    0: "UNKNOWN", 1: "NATIVE", 2: "WINDOWS_GUI", 3: "WINDOWS_CUI",
    5: "OS2_CUI", 7: "POSIX_CUI", 9: "WINDOWS_CE_GUI", 10: "EFI_APPLICATION",
}
MACHINE = {0x8664: "x64 (AMD64)", 0x14c: "x86 (I386)", 0xaa64: "ARM64"}
DLLCHARS = [
    (0x0020, "HIGH_ENTROPY_VA"), (0x0040, "DYNAMIC_BASE"),
    (0x0080, "FORCE_INTEGRITY"), (0x0100, "NX_COMPAT"),
    (0x0200, "NO_ISOLATION"), (0x0400, "NO_SEH"), (0x0800, "NO_BIND"),
    (0x1000, "APPCONTAINER"), (0x2000, "WDM_DRIVER"),
    (0x4000, "GUARD_CF"), (0x8000, "TERMINAL_SERVER_AWARE"),
]


def parse(path):
    with open(path, "rb") as f:
        data = f.read(4096)
        if data[:2] != b"MZ":
            raise ValueError("not an MZ/PE file")
        e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
        if len(data) < e_lfanew + 0x200:
            f.seek(0)
            data = f.read(e_lfanew + 0x400)
        if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
            raise ValueError("bad PE signature")
        coff = e_lfanew + 4
        machine, nsec, _tds, _psym, _nsym, opt_size, chars = \
            struct.unpack_from("<HHIIIHH", data, coff)
        opt = coff + 20
        magic = struct.unpack_from("<H", data, opt)[0]
        if magic != 0x20B:
            raise ValueError("not PE32+ (magic=0x%X)" % magic)
        link_major, link_minor = data[opt + 2], data[opt + 3]
        (size_code, size_init, size_uninit, entry, base_code) = \
            struct.unpack_from("<IIIII", data, opt + 4)
        image_base = struct.unpack_from("<Q", data, opt + 24)[0]
        sec_align, file_align = struct.unpack_from("<II", data, opt + 32)
        size_image, size_hdrs = struct.unpack_from("<II", data, opt + 56)
        subsystem, dllchars = struct.unpack_from("<HH", data, opt + 68)
        sectab = opt + opt_size
        sections = []
        for i in range(nsec):
            off = sectab + i * 40
            name = data[off:off + 8].rstrip(b"\0").decode("latin1", "replace")
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, off + 8)
            schars = struct.unpack_from("<I", data, off + 36)[0]
            sections.append(dict(name=name, vsize=vsize, vaddr=vaddr,
                                 rawsize=rawsize, rawptr=rawptr, chars=schars))
    return dict(
        path=path, machine=MACHINE.get(machine, hex(machine)), machine_raw=machine,
        magic="PE32+", linker_version="%d.%02d" % (link_major, link_minor),
        image_base=image_base, entry_point=entry, base_of_code=base_code,
        section_alignment=sec_align, file_alignment=file_align,
        size_of_image=size_image, size_of_headers=size_hdrs,
        subsystem=SUBSYSTEM.get(subsystem, str(subsystem)), subsystem_raw=subsystem,
        dll_characteristics=dllchars,
        dll_flags=[n for b, n in DLLCHARS if dllchars & b],
        num_sections=nsec, image_characteristics=chars,
        size_of_code=size_code, size_of_init=size_init, size_of_uninit=size_uninit,
        sections=sections,
    )


def fmt(r):
    L = []
    L.append("  file            : %s" % r["path"])
    L.append("  machine         : %s" % r["machine"])
    L.append("  magic           : %s" % r["magic"])
    L.append("  linker version  : %s" % r["linker_version"])
    L.append("  image base      : 0x%X" % r["image_base"])
    L.append("  entry point RVA : 0x%X" % r["entry_point"])
    L.append("  subsystem       : %s (%d)" % (r["subsystem"], r["subsystem_raw"]))
    L.append("  section align   : 0x%X" % r["section_alignment"])
    L.append("  file align      : 0x%X" % r["file_alignment"])
    L.append("  size of image   : 0x%X" % r["size_of_image"])
    L.append("  DllCharacteristics: 0x%04X  [%s]" %
             (r["dll_characteristics"], " ".join(r["dll_flags"])))
    L.append("  sections (%d):" % r["num_sections"])
    for s in r["sections"]:
        L.append("    %-8s vaddr=0x%08X vsize=0x%08X rawsize=0x%08X" %
                 (s["name"], s["vaddr"], s["vsize"], s["rawsize"]))
    return "\n".join(L)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("--json")
    a = ap.parse_args()
    reports = []
    for p in a.files:
        try:
            r = parse(p)
        except Exception as e:
            print("ERROR %s: %s" % (p, e), file=sys.stderr)
            return 2
        reports.append(r)
        print("PE report:")
        print(fmt(r))
        print()
    if len(reports) == 2:
        x, y = reports
        print("=== compare (structural fields that the shell must reproduce) ===")
        for k, la in [("image_base", "image base"), ("subsystem", "subsystem"),
                      ("machine", "machine"), ("magic", "magic"),
                      ("section_alignment", "section align"),
                      ("file_alignment", "file align"),
                      ("linker_version", "linker version")]:
            same = "OK " if x[k] == y[k] else "XX "
            print("  [%s] %-14s %s | %s" % (same, la, x[k], y[k]))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(reports, f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
