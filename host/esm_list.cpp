// esm_list.cpp -- runnable host #3: walk every record/GRUP header of a plugin (.esm/.esp/.esl) with the
// engine's OWN plugin reader (TESFile), reconstructed. Oracle: project-internal tooling --list.
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does
//:
//   * the record-signature table's sig column (DAT_142078218, 24-byte entries {name, sig, ...}) is filled
//     lazily by the first TESForm constructor (0x1401e3020: sig = first 4 bytes of the type name, guard
//     DAT_1421a3c74); the host does that same fill, since it constructs no forms,
//   * a 0x4C8-byte TESFile from the MemoryManager (sub_14010b9f0), ctor sub_1401c9b20(f, dir, name, 0x800,
//     mode 0 = read, parent 0) (opens, reads the TES4 header and master list, closes),
//   * masters opened and resolved as the data handler does (indices 0..n-1, plugin = n; see below),
//   * OpenTES sub_1401ca460(f, 0, 0) -> TES4 header current; NextForm sub_1401cd400(f, 0, 1) steps through
//     every header in file order (entering each GRUP); Close sub_1401cac40(f, 1).
// The current 24-byte header sits at +0x284 {sig, size, flags|label, formID|groupType}; +0x2A8 is its
// file offset. The engine does not track GRUP nesting; the host derives depth from offsets + GRUP size.
// Output per header (esm_oracle.py --list format):
//   <depth> GRUP <label> <type> <size>    |    <depth> <SIG> <formID> <flags> <dataSize>
// Usage: esm_list <absolute Data dir with trailing \> <plugin name> <out.txt>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include <vector>
#include "global_names.h"  // global names

extern "C" {
extern char DAT_142078218[];          // record-signature table: 0x8a entries x 24 bytes {const char* name; u32 sig; ...}
extern unsigned char DAT_1421a3c74;   // "sig column filled" guard
void* sub_14010b9f0(unsigned long long size);                                   // MemoryManager alloc
void* sub_1401c9b20(void* self, const char* dir, const char* name, unsigned bufSize, int mode, void* parent);
void sub_1401cc6c0(void* self, unsigned char compileIndex);
bool sub_1401ca460(void* self, int mode, int forceWrite);                       // OpenTES
bool sub_1401cd400(void* self, int skipIgnored, int noSubrecords);              // NextForm
void sub_1401cac40(void* self, int flag);                                       // Close
bool sub_1401cbaf0(void* self, long long* loadedFiles);                         // ResolveMasters
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS* ep) {
    char* base = (char*)GetModuleHandleA(NULL);
    fprintf(stderr, "CRASH code=0x%08lx at rva 0x%llx\n", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)((char*)ep->ExceptionRecord->ExceptionAddress - base));
    CONTEXT ctx = *ep->ContextRecord;
    if (ctx.Rip < (DWORD64)base || ctx.Rip > (DWORD64)base + 0x10000000) {
        fprintf(stderr, "  bad RIP 0x%llx; return address rva 0x%llx\n", (unsigned long long)ctx.Rip,
                (unsigned long long)(*(DWORD64*)ctx.Rsp - (DWORD64)base));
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
    if (argc < 4) { fprintf(stderr, "usage: esm_list <Data dir\\> <plugin> <out.txt>\n"); return 2; }
    SetUnhandledExceptionFilter(on_crash);
    if (!g_TESForm_ctor_flag) {                       // what the first TESForm ctor does
        for (int k = 0; k < 0x8a; ++k) {
            char* e = g_pszNONE + 24 * k;
            memcpy(e + 8, *(const char**)e, 4);
        }
        g_TESForm_ctor_flag = 1;
    }
    char* f = (char*)sub_14010b9f0(0x4c8);
    sub_1401c9b20(f, argv[1], argv[2], 0x800, 0, NULL);
    if (*(unsigned*)f) { fprintf(stderr, "TESFile ctor status %u\n", *(unsigned*)f); return 1; }
    // Load order as TESDataHandler builds it for this one plugin: its masters (the MAST list the ctor read
    // into the BSSimpleList<const char*> at +0x440, count +0x460) get compile indices 0..n-1 in MAST
    // order, are linked into a BSSimpleList<TESFile*> {item, next} and resolved with ResolveMasters
    // (sub_1401cbaf0); the plugin itself gets index n. Form IDs are then normalised exactly as in game.
    unsigned nmast = *(unsigned*)(f + 0x460);
    std::vector<void*> nodes(2 * (nmast + 1), nullptr);
    unsigned idx = 0;
    for (void** name = (void**)(f + 0x440); name && *name && idx < nmast; name = (void**)name[1], ++idx) {
        char* m = (char*)sub_14010b9f0(0x4c8);
        sub_1401c9b20(m, argv[1], (const char*)*name, 0x800, 0, NULL);
        if (*(unsigned*)m) { fprintf(stderr, "master %s: TESFile status %u\n", (const char*)*name, *(unsigned*)m); return 1; }
        sub_1401cc6c0(m, (unsigned char)idx);
        nodes[2 * idx] = m;
        nodes[2 * idx + 1] = idx + 1 < nmast ? &nodes[2 * (idx + 1)] : nullptr;
    }
    if (nmast && !sub_1401cbaf0(f, (long long*)nodes.data())) { fprintf(stderr, "ResolveMasters failed\n"); return 1; }
    sub_1401cc6c0(f, (unsigned char)nmast);
    if (!sub_1401ca460(f, 0, 0)) { fprintf(stderr, "OpenTES failed, status %u\n", *(unsigned*)f); return 1; }
    FILE* out = fopen(argv[3], "w");
    std::vector<unsigned long long> ends;
    unsigned long long nrec = 0, ngrp = 0;
    do {
        unsigned long long off = *(unsigned*)(f + 0x2a8);
        while (!ends.empty() && off >= ends.back()) ends.pop_back();
        unsigned sig = *(unsigned*)(f + 0x284), size = *(unsigned*)(f + 0x288);
        unsigned a = *(unsigned*)(f + 0x28c), b = *(unsigned*)(f + 0x290);
        if (!memcmp(&sig, "GRUP", 4)) {
            fprintf(out, "%zu GRUP %08x %d %08x\n", ends.size(), a, (int)b, size);
            ends.push_back(off + size);
            ++ngrp;
        } else {
            fprintf(out, "%zu %.4s %08x %08x %08x\n", ends.size(), (const char*)&sig, b, a, size);
            ++nrec;
        }
    } while (sub_1401cd400(f, 0, 1));
    fclose(out);
    sub_1401cac40(f, 1);
    printf("%s: %llu records, %llu groups\n", argv[2], nrec, ngrp);
    return 0;
}
