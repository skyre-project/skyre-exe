// bsr_extract.cpp -- runnable host #2: read EVERY entry of a .bsa through the engine's modern
// BSResource path (the one the game's asset loader uses, incl. LZ4-compressed SSE entries).
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does:
//   * a BSResource::LooseFileLocation for "data\" (built inline, as the engine does on the stack:
//     vtable + BSFixedString path at +0x10),
//   * sub_140ecf2e0(archiveName, location, listener) registers the archive with BSResource (parses
//     the BSA through sub_140ec5cf0 and fills the global entry index); the engine calls
//     listener->vtbl[1](listener, dir, name, id) for every registered file,
//   * per file: sub_140ec89c0(cursor, id, &stream) builds its ArchiveStream / CompressedArchiveStream,
//     the stream is read through vtable slot 6 (Read(dst, n, &got)) and released (sub_140ec9f10).
// Output: "dir\name size fnv64" per entry (bsa_oracle.py --name-digest writes the same).
// Run from the game folder (the location resolves "data\<archive>"):
//   cd "<Skyrim Special Edition>" && <repo>\decomp\out\bsr_extract.exe "Skyrim - Animations.bsa" out.txt
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include <vector>
#include <string>

extern "C" {
extern char vtbl_1417ff6e0[];                          // BSResource::LooseFileLocation vftable
void sub_140eb0f90(void* fixedString, const char* s);  // BSFixedString ctor
void sub_140ecf2e0(const char* archive, void* location, void* listener);
bool sub_140ec89c0(char* cursor, const void* id, void** outStream);
void sub_140ec9f10(void** streamSlot);                 // release a stream reference
char sub_140ece070(unsigned char a1);                  // BSResource::Initialize
// BSR_PROBE diagnostics only
extern char vtbl_141a44c70[];                          // BSResource::{anon}::LocationTree vftable
char sub_140edbb80(char* path, unsigned long long* sizeOut);
void* sub_140ec5cf0(void* rec, const char* name, void* loc, bool b);
}

struct Rec { std::string path; unsigned char id[12]; };
static std::vector<Rec> g_recs;

struct Listener { void** vt; };
static void on_file(Listener*, const char* dir, const char* name, const unsigned char* id) {
    Rec r;
    r.path = std::string(dir ? dir : "") + "\\" + (name ? name : "");
    memcpy(r.id, id, 12);
    g_recs.push_back(r);
}
static void nop_slot(Listener*) {}
static void* g_listener_vt[4] = {(void*)&nop_slot, (void*)&on_file, (void*)&nop_slot, (void*)&nop_slot};

typedef unsigned (*ReadFn)(void* self, void* dst, size_t n, size_t* got);

static unsigned long long fnv64(const unsigned char* p, size_t n) {
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS* ep) {
    char* base = (char*)GetModuleHandleA(NULL);
    fprintf(stderr, "CRASH code=0x%08lx at rva 0x%llx\n", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)((char*)ep->ExceptionRecord->ExceptionAddress - base));
    CONTEXT ctx = *ep->ContextRecord;
    // a call through a bad pointer leaves RIP outside any module: the caller is at [RSP]
    if (ctx.Rip < (DWORD64)base || ctx.Rip > (DWORD64)base + 0x10000000) {
        fprintf(stderr, "  bad RIP 0x%llx; return address rva 0x%llx; rcx=0x%llx rdx=0x%llx\n",
                (unsigned long long)ctx.Rip, (unsigned long long)(*(DWORD64*)ctx.Rsp - (DWORD64)base),
                (unsigned long long)ctx.Rcx, (unsigned long long)ctx.Rdx);
        ctx.Rip = *(DWORD64*)ctx.Rsp; ctx.Rsp += 8;
    }
    for (int i = 0; i < 24 && ctx.Rip; ++i) {
        DWORD64 img = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &img, NULL);
        fprintf(stderr, "  #%02d rva 0x%llx\n", i, (unsigned long long)(ctx.Rip - (DWORD64)base));
        if (!rf) { ctx.Rip = *(DWORD64*)ctx.Rsp; ctx.Rsp += 8; continue; }
        void* hd = NULL; DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, rf, &ctx, &hd, &est, NULL);
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: bsr_extract <archive name under data\\> <out.txt>\n"); return 2; }
    SetUnhandledExceptionFilter(on_crash);
    sub_140ece070(0);   // BSResource::Initialize, as the engine's startup does (EntryDB, location tree, registry)
    static char location[0x40];
    *(void**)location = vtbl_1417ff6e0;
    sub_140eb0f90(location + 0x10, "data\\");
    Listener listener = {g_listener_vt};
    if (getenv("BSR_PROBE")) {   // step through what sub_140ecf2e0 does, printing each result
        std::string p = std::string("data\\") + argv[1];
        unsigned long long sz = 0;
        char* fs1 = 0; char* fs2 = 0; char* fs3 = 0;
        sub_140eb0f90(&fs1, argv[1]); sub_140eb0f90(&fs2, ""); sub_140eb0f90(&fs3, argv[1]);
        printf("probe fixedstring [%s]=%p [%s]=%p again=%p\n", fs1, fs1, fs2, fs2, fs3);
        int ex = (int)sub_140edbb80((char*)p.c_str(), &sz);
        printf("probe exists(%s) = %d size=%llu\n", p.c_str(), ex, sz);
        void* st = NULL; void* loc = NULL;
        typedef int (*OpenFn)(void*, const char*, void**, void**, int);
        int rc = (*(OpenFn*)(*(char**)location + 0x18))(location, argv[1], &st, &loc, 0);
        printf("probe location.open = %d stream=%p loc=%p\n", rc, st, loc);
        if (st) {
            char* o = (char*)st - 0x30;
            printf("probe stream strings root=[%s] dir=[%s] file=[%s]\n", *(char**)(o + 8) ? *(char**)(o + 8) : "(null)",
                   *(char**)(o + 0x10) ? *(char**)(o + 0x10) : "(null)", *(char**)(o + 0x18) ? *(char**)(o + 0x18) : "(null)");
            typedef unsigned (*V1)(void*);
            unsigned v1 = (*(V1*)(*(char**)st + 8))(st);
            printf("probe stream.vslot1 = %u (flags +0x10=%x) base status=%08x size=%llu\n", v1,
                   *(unsigned*)((char*)st + 0x10), *(unsigned*)((char*)st - 0x10),
                   *(unsigned long long*)((char*)st + 8));
        }
        static char tree[0x20];
        *(void**)tree = vtbl_141a44c70; *(void**)(tree + 0x10) = location;
        static char arc[0x50];
        sub_140ec5cf0(arc, argv[1], tree, true);
        for (int i = 0; i < 0x50; i += 8) printf("  arc+%02x = %016llx\n", i, *(unsigned long long*)(arc + i));
        char* h = *(char**)(arc + 0x48);   // parsed directory (handle): +0x10 folders, +0x28 table, +0x40 files
        if (h) {
            unsigned nf = *(unsigned*)(h + 0x10);
            printf("  dir: flags=%08x folders=%u files=%u table=%p\n", *(unsigned*)(h + 0xc), nf,
                   *(unsigned*)(h + 0x40), *(void**)(h + 0x28));
            for (unsigned i = 0; i < nf && i < 4; ++i) {
                char* fr = *(char**)(h + 0x28) + 0x18ull * i;
                printf("    folder[%u] +0=%016llx count=%u recs=%p\n", i, *(unsigned long long*)fr,
                       *(unsigned*)(fr + 8), *(void**)(fr + 0x10));
            }
        }
        fflush(stdout);
    }
    printf("registering %s\n", argv[1]); fflush(stdout);
    sub_140ecf2e0(argv[1], location, &listener);
    printf("registered %zu files\n", g_recs.size()); fflush(stdout);
    FILE* out = fopen(argv[2], "w");
    std::vector<unsigned char> buf;
    unsigned ok = 0, bad = 0;
    for (auto& r : g_recs) {
        char cursor[0xb0] = {0};
        void* stream = NULL;
        size_t total = 0, got = 0;
        typedef unsigned (*SlotFn)(void* self);
        if (sub_140ec89c0(cursor, r.id, &stream) && stream &&
            (*(SlotFn*)(*(char**)stream + 8))(stream) == 0) {      // DoOpen (slot 1): LZ4 state, file handle
            total = (size_t) * (unsigned long long*)((char*)stream + 8);
            buf.resize(total + 1);
            size_t pos = 0;
            while (pos < total) {
                size_t n = 0;
                unsigned rc = (*(ReadFn*)(*(char**)stream + 0x30))(stream, buf.data() + pos, total - pos, &n);
                if (rc || !n) break;
                pos += n;
            }
            got = pos;
            (*(SlotFn*)(*(char**)stream + 0x10))(stream);            // DoClose (slot 2)
        }
        if (stream) sub_140ec9f10(&stream);
        if (got == total && total) ++ok; else ++bad;
        fprintf(out, "%s %08zx %016llx\n", r.path.c_str(), got, fnv64(buf.data(), got));
    }
    fclose(out);
    printf("read %u entries, %u short/failed\n", ok, bad);
    return bad ? 1 : 0;
}
