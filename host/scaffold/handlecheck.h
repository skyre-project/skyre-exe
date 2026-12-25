// handlecheck.h -- BOOT_HANDLECHECK=1[,<ms>]: watch the engine's global reference-handle table for corrupted entries
// (OUR scaffolding, GPL-3.0-or-later). The table (DAT_1421a4280, 2^20 entries of 16 bytes: u32 flags -- bit 26 active,
// bits 20..25 generation, low 20 bits the free-list link -- and at +8 the BSHandleRefObject*, i.e. ref + 0x20) is a
// static global, so the guard heap cannot see writes to it. A thread scans it every <ms> (default 1000) and reports each
// active entry that turns bad -- pointer misaligned, unmapped, not one of our vtable copies at ref+0, or the ref's own
// handle field (+0x28 >> 11) naming a different index -- once, with what is there now (scaffold/introspect.h) and the
// time since the previous clean scan. Built after crashes where sub_1402ba8b0 got an odd-aligned "ref" from a handle.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

namespace handlecheck {
static char* g_table;
static DWORD g_period = 1000;
static std::vector<unsigned char>* g_reported;

template <class NearSym>
static DWORD WINAPI scan(void* ns) {
    NearSym& near_sym = *(NearSym*)ns;
    DWORD t0 = GetTickCount(), last_clean = t0;
    unsigned long long scans = 0;
    for (;;) {
        Sleep(g_period);
        unsigned bad_now = 0;
        for (unsigned idx = 1; idx < (1u << 20); ++idx) {
            const unsigned flags = *(volatile unsigned*)(g_table + 16ull * idx);
            if (!(flags & 0x4000000)) continue;
            const unsigned long long p = *(volatile unsigned long long*)(g_table + 16ull * idx + 8);
            if (!p) continue;
            const char* why = nullptr;
            if (p & 0xF) why = "misaligned";
            else if (!introspect::readable((void*)(p - 0x20), 0x30)) why = "not mapped";
            else {
                const unsigned self = *(const unsigned*)(p + 8);      // ref+0x28: refcount | index << 11
                if ((self >> 11) != idx) why = "ref names another index";
                else if (introspect::class_of((void*)(p - 0x20), near_sym).empty()) why = "no vtable of ours at the ref";
            }
            if (!why) continue;
            ++bad_now;
            if ((*g_reported)[idx]) continue;
            (*g_reported)[idx] = 1;
            fprintf(stderr, "boot: handlecheck: entry %#x (flags %08x, gen %u) %s: holds %016llx  [%s]  (+%lu ms, last clean "
                            "scan %lu ms earlier)\n", idx, flags, (flags >> 20) & 0x3f, why, p,
                    introspect::describe(p, near_sym).c_str(), GetTickCount() - t0, GetTickCount() - last_clean);
            if (introspect::readable((void*)(p - 0x20), 0x30)) {
                const unsigned long long* q = (const unsigned long long*)(p - 0x20);
                fprintf(stderr, "boot:   ref-0x20..: %016llx %016llx %016llx %016llx %016llx %016llx\n", q[0], q[1], q[2], q[3],
                        q[4], q[5]);
            }
            fflush(stderr);
        }
        if (!bad_now) last_clean = GetTickCount();
        if (++scans % 60 == 0) {
            fprintf(stderr, "boot: handlecheck: %llu scans, %u bad entries now\n", scans, bad_now);
            fflush(stderr);
        }
    }
}
template <class NearSym>
static void install(const char* spec, NearSym near_sym) {
    if (const char* c = strchr(spec, ',')) g_period = (DWORD)atoi(c + 1);
    for (const auto& s : scaffold::all_syms())
        if (s.second == "DAT_1421a4280") { g_table = (char*)s.first; break; }
    if (!g_table) { fprintf(stderr, "boot: handlecheck: DAT_1421a4280 not in the map\n"); return; }
    g_reported = new std::vector<unsigned char>(1u << 20);
    static NearSym ns = near_sym;
    CreateThread(nullptr, 0, scan<NearSym>, &ns, 0, nullptr);
    fprintf(stderr, "boot: handlecheck: scanning the handle table at %p every %lu ms\n", g_table, g_period);
}
}  // namespace handlecheck
