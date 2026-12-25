// bsa_list.cpp -- runnable host for the first from-source artifact (docs/decomp/bsa-artifact-plan.md).
//
// Thin scaffolding, NOT Bethesda code: it drives the RECONSTRUCTED archive reader the way the
// engine's own open path does (sub_140eb4ba0: allocate 0x230 bytes, construct the archive with
// sub_140eb74b0(mem, path, 0x40000, 0, flag), then check the stream's "open" byte at +0x44).
// Built with `decomp\build.bat --host bsa_list`; every not-yet-reconstructed callee is a trapping
// stub, so a run either succeeds or names the next function to reconstruct.
//
// Archive object layout used here (read off sub_140eb74b0):
//   +0x044 u8   underlying file stream opened
//   +0x190      BSA header as read from disk (0x24 bytes): magic 'BSA\0', version,
//               folder-record offset, archive flags, folder count, file count,
//               total folder-name length, total file-name length, file flags (+0x1B0)
//   +0x1B8 ptr  folder table, folderCount entries of 0x18 bytes (name hash first)
//   +0x208 u8   archive state flags
//
//   out\bsa_list.exe "<Data>\Skyrim - Misc.bsa"  [--folders N]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

// Crash reporter: exception code, faulting RVA, data address, and an unwound call stack as
// RVAs of THIS image (resolve with decomp/build/shell.map, project-internal tooling).
static LONG WINAPI on_crash(EXCEPTION_POINTERS* ep) {
    char* base = (char*)GetModuleHandleA(NULL);
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    fprintf(stderr, "CRASH code=0x%08lx at rva 0x%llx", er->ExceptionCode,
            (unsigned long long)((char*)er->ExceptionAddress - base));
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        fprintf(stderr, " (%s 0x%llx)", er->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)er->ExceptionInformation[1]);
    fprintf(stderr, "\n");
    CONTEXT ctx = *ep->ContextRecord;
    for (int i = 0; i < 24 && ctx.Rip; ++i) {
        DWORD64 img = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &img, NULL);
        fprintf(stderr, "  #%02d rva 0x%llx%s\n", i, (unsigned long long)(ctx.Rip - (DWORD64)base),
                img == (DWORD64)base ? "" : "  (other module)");
        if (!rf) {                                   // leaf: return address at [rsp]
            ctx.Rip = *(DWORD64*)ctx.Rsp;
            ctx.Rsp += 8;
            continue;
        }
        void* hd = NULL; DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, rf, &ctx, &hd, &est, NULL);
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

extern "C" {
// archive constructor (retail 0x140eb74b0): (this, path, flags, ?, ?) -> this
void* sub_140eb74b0(void* self, const char* path, unsigned flags, long long a4, char a5);
// archive entry factory (retail 0x140eb8720): (archive, folder, index, flag, name) -> stream object
// (plain 0x190-byte or compressed 0x1b0-byte archive file), or null
void* sub_140eb8720(void* arc, unsigned long long folder, unsigned long long idx, int flag, const char* name);
}

// stream protocol: read fn pointer at +0x10: (self, buf, n, sizes, count) -> bytes read
typedef unsigned (*ReadFn)(void*, void*, unsigned, unsigned*, unsigned);

static unsigned long long fnv64(const unsigned char* p, size_t n) {
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static unsigned char u8(const void* p, size_t off) { return ((const unsigned char*)p)[off]; }
static unsigned u32(const void* p, size_t off) { unsigned v; memcpy(&v, (const char*)p + off, 4); return v; }
static unsigned long long u64(const void* p, size_t off) {
    unsigned long long v; memcpy(&v, (const char*)p + off, 8); return v;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: bsa_list <archive.bsa> [--folders N]\n");
        return 2;
    }
    SetUnhandledExceptionFilter(on_crash);
    unsigned show = 10;
    for (int i = 2; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--folders")) show = (unsigned)atoi(argv[i + 1]);

    void* mem = calloc(1, 0x230);
    printf("opening %s\n", argv[1]);
    fflush(stdout);
    void* arc = sub_140eb74b0(mem, argv[1], 0x40000, 0, 0);
    if (!arc) {
        printf("constructor returned null\n");
        return 1;
    }
    // the engine's open path (sub_140eb4ba0) registers the archive in its global list and takes a
    // reference (+0x188); entry streams add/release their own, so the host must hold one too
    _InterlockedIncrement((volatile long*)((char*)arc + 0x188));
    printf("stream open(+0x44)=%u  state(+0x208)=0x%x\n", u8(arc, 0x44), u8(arc, 0x208));
    printf("header: magic=%08x version=%u folderOffset=%u archiveFlags=0x%x\n",
           u32(arc, 0x190), u32(arc, 0x194), u32(arc, 0x198), u32(arc, 0x19c));
    printf("        folders=%u files=%u folderNames=%u fileNames=%u fileFlags=0x%x\n",
           u32(arc, 0x1a0), u32(arc, 0x1a4), u32(arc, 0x1a8), u32(arc, 0x1ac), u32(arc, 0x1b0) & 0xffff);
    const unsigned char* folders = (const unsigned char*)u64(arc, 0x1b8);
    unsigned nf = u32(arc, 0x1a0);
    if (folders) {
        for (unsigned i = 0; i < nf && i < show; ++i)
            printf("  folder[%u] hash=%016llx  +8=%08x  +0x10=%016llx\n", i,
                   u64(folders, 0x18ull * i), u32(folders, 0x18ull * i + 8), u64(folders, 0x18ull * i + 0x10));
    } else {
        printf("  (no folder table)\n");
    }
    // --dump: every file record the engine parsed (folder hash, file hash, size, offset), one
    // per line, in the exact format project-internal tooling --dump prints -> diff the two.
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--dump") || !folders) continue;
        FILE* out = (i + 1 < argc) ? fopen(argv[i + 1], "w") : stdout;
        for (unsigned f = 0; f < nf; ++f) {
            const unsigned char* fr = folders + 0x18ull * f;
            unsigned cnt = u32(fr, 8);
            const unsigned char* recs = (const unsigned char*)u64(fr, 0x10);
            for (unsigned k = 0; k < cnt && recs; ++k)
                fprintf(out, "%016llx %016llx %08x %08x\n", u64(fr, 0), u64(recs, 0x10ull * k),
                        u32(recs, 0x10ull * k + 8), u32(recs, 0x10ull * k + 12));
        }
        if (out != stdout) fclose(out);
    }
    // --extract-digest OUT: open EVERY entry through the engine's entry factory, read it through
    // the entry stream, and write "folderhash filehash size fnv64(content)" (bsa_oracle.py
    // --extract-digest writes the same from the raw archive). Objects are destroyed via vtable[0].
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--extract-digest") || !folders) continue;
        FILE* out = (i + 1 < argc) ? fopen(argv[i + 1], "w") : stdout;
        unsigned ok = 0, bad = 0;
        static unsigned char buf[64 << 20];
        for (unsigned f = 0; f < nf; ++f) {
            const unsigned char* fr = folders + 0x18ull * f;
            unsigned cnt = u32(fr, 8);
            const unsigned char* recs = (const unsigned char*)u64(fr, 0x10);
            for (unsigned k = 0; k < cnt && recs; ++k) {
                unsigned want = u32(recs, 0x10ull * k + 8) & 0x3fffffff;
                void* fo = sub_140eb8720(arc, f, k, 0, "");
                unsigned got = 0;
                if (fo) {
                    unsigned one = 1;
                    got = (*(ReadFn*)((char*)fo + 0x10))(fo, buf, want < sizeof buf ? want : sizeof buf, &one, 1);
                    typedef void (*Dtor)(void*, unsigned);
                    (*(Dtor*)(*(char**)fo))(fo, 1);
                }
                if (fo && got == want) ++ok; else ++bad;
                fprintf(out, "%016llx %016llx %08x %016llx\n", u64(fr, 0), u64(recs, 0x10ull * k),
                        got, fnv64(buf, got));
            }
        }
        if (out != stdout) fclose(out);
        printf("extracted %u entries, %u short/failed\n", ok, bad);
    }
    fflush(stdout);
    return u8(arc, 0x44) ? 0 : 1;
}
