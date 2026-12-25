"""pe.py -- minimal PE32+ reader for the SkyRE exe builder (reads YOUR SkyrimSE.exe; nothing of it is stored here).

  from pe import Image
  img = Image(path); img.read(rva, n) -> bytes; img.sections -> [(name, rva, vsize, raw_off, raw_size, flags)]
  img.relocs() -> sorted list of rvas carrying an IMAGE_REL_BASED_DIR64 base relocation
"""
import struct


class Image:
    def __init__(self, path):
        self.path = path
        self.b = open(path, "rb").read()
        b = self.b
        if b[:2] != b"MZ":
            raise ValueError("not a PE file: %s" % path)
        pe = struct.unpack_from("<I", b, 0x3C)[0]
        if b[pe:pe + 4] != b"PE\0\0":
            raise ValueError("not a PE file: %s" % path)
        self.machine, nsec = struct.unpack_from("<HH", b, pe + 4)
        self.timestamp = struct.unpack_from("<I", b, pe + 8)[0]
        optsz = struct.unpack_from("<H", b, pe + 20)[0]
        opt = pe + 24
        if struct.unpack_from("<H", b, opt)[0] != 0x20B:
            raise ValueError("not a 64-bit image")
        self.entry = struct.unpack_from("<I", b, opt + 16)[0]
        self.image_base = struct.unpack_from("<Q", b, opt + 24)[0]
        ndirs = struct.unpack_from("<I", b, opt + 108)[0]
        self.dirs = [struct.unpack_from("<II", b, opt + 112 + 8 * i) for i in range(ndirs)]
        sh = opt + optsz
        self.sections = []
        for i in range(nsec):
            o = sh + 40 * i
            name = b[o:o + 8].rstrip(b"\0").decode("latin1")
            vsize, rva, rsize, roff = struct.unpack_from("<IIII", b, o + 8)
            flags = struct.unpack_from("<I", b, o + 36)[0]
            self.sections.append((name, rva, vsize, roff, rsize, flags))

    def section_of(self, rva):
        for s in self.sections:
            if s[1] <= rva < s[1] + max(s[2], s[4]):
                return s
        return None

    def read(self, rva, n):
        """n bytes at rva; bytes past a section's file-backed part read as zero (like the loader)"""
        out = bytearray()
        while n > 0:
            s = self.section_of(rva)
            if s is None:
                raise ValueError("rva 0x%x is not in any section" % rva)
            name, srva, vsize, roff, rsize, flags = s
            end = srva + max(vsize, rsize)
            take = min(n, end - rva)
            off = rva - srva
            filepart = max(0, min(take, rsize - off))
            out += self.b[roff + off:roff + off + filepart]
            out += b"\0" * (take - filepart)
            rva += take
            n -= take
        return bytes(out)

    def relocs(self):
        rva, size = self.dirs[5] if len(self.dirs) > 5 else (0, 0)
        out = []
        if not size:
            return out
        data = self.read(rva, size)
        p = 0
        while p + 8 <= len(data):
            page, blk = struct.unpack_from("<II", data, p)
            if blk < 8:
                break
            for k in range((blk - 8) // 2):
                e = struct.unpack_from("<H", data, p + 8 + 2 * k)[0]
                if e >> 12 == 10:                       # IMAGE_REL_BASED_DIR64
                    out.append(page + (e & 0xFFF))
            p += blk
        return sorted(out)
