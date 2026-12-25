// scaffold/calltrace.h -- BOOT_CALLTRACE=<list file>[|<out file>]: record every call of the listed functions with its
// arguments and its result, for tools/ttd/calldiff.py to compare with the same scene recorded in retail (ttdcalls.py on a
// TTD trace). OUR scaffolding (GPL-3.0-or-later); the idea follows nv-rs's nv-trace (record both, report the first call
// whose arguments or answer differ), the code is ours.
//
// List: one function per line, "<va hex> [max] [types]" ('#' starts a comment); max = calls recorded per function (default 2000),
// after which its breakpoint is removed for good. types: one letter per rcx rdx r8 r9 (calldiff.py's column); 'v' or 'm'
// there also records the 16 bytes the argument points at, as m<i>=<hex>; 'r' (a form) records the 16 bytes at +0x10,
// which hold its form ID at +0x14, so calldiff.py can pair calls by the object they are about. A types suffix
// "@<hex off>[:<len>]" (e.g. "m---@60:48/f") makes every 'm' record <len> bytes (max 64, default 16) at arg+off instead. Entry: int3 + single-step re-arm, as BOOT_TRACE_CALLS. Return: a
// hardware execute breakpoint on the return address, per thread (DR0-DR3, so four nested listed calls per thread; a
// deeper one keeps its entry and loses its result), matched by rsp so recursion pairs up.
//
// Output (text, flushed per line so a crash keeps it; default calltrace.txt in the working directory):
//   CALLTRACE1 base=<image base> image=<size>
//   T <tid> start=<address>            first record of a thread: its start routine
//   E <seq> <tid> <va> <rcx> <rdx> <r8> <r9> <xmm0> <xmm1> <xmm2> <xmm3> <rsp> from=<return address> [m<i>=<hex>]
//   R <seq> <tid> <va> <rax> <xmm0>    seq = the entry it answers
// Registers in hex; xmm = the low 64 bits.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace calltrace {
struct Fn {
    ULONG_PTR addr;
    unsigned long long va;
    unsigned char byte;
    LONG max;
    volatile LONG n;
    char spec[8];
    unsigned moff, mlen;   // 'm' args: bytes [arg+moff, arg+moff+mlen)
};
struct Frame {
    ULONG_PTR ret, rsp;
    long long seq;
    int fn;
};
static std::vector<Fn> g_fn;                      // sorted by addr
static FILE* g_out;
static CRITICAL_SECTION g_cs;
static volatile LONG64 g_seq;
static ULONG_PTR g_base;
static __declspec(thread) int t_rearm = -1;
static __declspec(thread) Frame t_fr[4];
static __declspec(thread) unsigned t_used;        // DR slots in use, one bit each
static __declspec(thread) bool t_seen;

static int find(ULONG_PTR a) {
    size_t lo = 0, hi = g_fn.size();
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_fn[m].addr < a) lo = m + 1;
        else hi = m;
    }
    return lo < g_fn.size() && g_fn[lo].addr == a ? (int)lo : -1;
}

static unsigned long long xlo(const M128A& x) { return (unsigned long long)x.Low; }

static void thread_line() {
    typedef LONG(NTAPI * QIT)(HANDLE, int, PVOID, ULONG, PULONG);
    static QIT q = (QIT)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    void* start = nullptr;
    if (q) q(GetCurrentThread(), 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
    fprintf(g_out, "T %lu start=%llx\n", GetCurrentThreadId(), (unsigned long long)start);
}

static void plant(Fn& f) {
    DWORD old;
    VirtualProtect((void*)f.addr, 1, PAGE_EXECUTE_READWRITE, &old);
    *(unsigned char*)f.addr = 0xCC;
    FlushInstructionCache(GetCurrentProcess(), (void*)f.addr, 1);
}

static void unplant(Fn& f) {
    *(unsigned char*)f.addr = f.byte;
    FlushInstructionCache(GetCurrentProcess(), (void*)f.addr, 1);
}

static void set_dr(CONTEXT* c, int slot, ULONG_PTR a) {
    (&c->Dr0)[slot] = a;
    unsigned long long mask = (3ull << (2 * slot)) | (0xFull << (16 + 4 * slot));
    c->Dr7 = (c->Dr7 & ~mask) | (1ull << (2 * slot));   // local enable, execute, length 1
}

static void clear_dr(CONTEXT* c, int slot) {
    (&c->Dr0)[slot] = 0;
    c->Dr7 &= ~(3ull << (2 * slot));
}

static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    CONTEXT* c = ep->ContextRecord;
    if (code == EXCEPTION_BREAKPOINT) {
        int i = find((ULONG_PTR)ep->ExceptionRecord->ExceptionAddress);
        if (i < 0) return EXCEPTION_CONTINUE_SEARCH;
        Fn& f = g_fn[i];
        LONG k = InterlockedIncrement(&f.n);
        if (k <= f.max) {
            long long seq = InterlockedIncrement64(&g_seq);
            EnterCriticalSection(&g_cs);
            if (!t_seen) {
                t_seen = true;
                thread_line();
            }
            fprintf(g_out, "E %lld %lu %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx", seq, GetCurrentThreadId(), f.va,
                    c->Rcx, c->Rdx, c->R8, c->R9, xlo(c->Xmm0), xlo(c->Xmm1), xlo(c->Xmm2), xlo(c->Xmm3), c->Rsp);
            fprintf(g_out, " from=%llx", (unsigned long long)*(ULONG_PTR*)c->Rsp);
            ULONG_PTR argv[4] = {c->Rcx, c->Rdx, c->R8, c->R9};
            for (int a = 0; a < 4 && f.spec[a]; ++a) {
                if (f.spec[a] != 'v' && f.spec[a] != 'm' && f.spec[a] != 'r') continue;
                ULONG_PTR at = argv[a] + (f.spec[a] == 'r' ? 0x10 : f.spec[a] == 'm' ? f.moff : 0);
                unsigned len = f.spec[a] == 'm' ? f.mlen : 16;
                MEMORY_BASIC_INFORMATION mi;
                if (!argv[a] || !VirtualQuery((void*)at, &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
                    (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || (ULONG_PTR)mi.BaseAddress + mi.RegionSize < at + len)
                    continue;
                fprintf(g_out, " m%d=", a);
                for (unsigned b = 0; b < len; ++b) fprintf(g_out, "%02x", ((unsigned char*)at)[b]);
            }
            fputc('\n', g_out);
            fflush(g_out);
            LeaveCriticalSection(&g_cs);
            // forget frames whose call is over without our seeing the return (an exception unwound past it)
            for (int s = 0; s < 4; ++s)
                if ((t_used >> s & 1) && t_fr[s].rsp <= c->Rsp) {
                    clear_dr(c, s);
                    t_used &= ~(1u << s);
                }
            for (int s = 0; s < 4; ++s)
                if (!(t_used >> s & 1)) {
                    t_fr[s] = {*(ULONG_PTR*)c->Rsp, c->Rsp, seq, i};
                    t_used |= 1u << s;
                    set_dr(c, s, t_fr[s].ret);
                    break;
                }
        }
        unplant(f);
        c->Rip = f.addr;
        if (k < f.max) {
            t_rearm = i;
            c->EFlags |= 0x100;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    bool mine = false;
    unsigned hit = (unsigned)(c->Dr6 & 0xF) & t_used;
    if (hit) {
        mine = true;
        for (int s = 0; s < 4; ++s) {
            if (!(hit >> s & 1)) continue;
            Frame& fr = t_fr[s];
            if (c->Rsp != fr.rsp + 8) continue;          // the same return address reached by a deeper call
            EnterCriticalSection(&g_cs);
            fprintf(g_out, "R %lld %lu %llx %llx %llx\n", fr.seq, GetCurrentThreadId(), g_fn[fr.fn].va, c->Rax, xlo(c->Xmm0));
            fflush(g_out);
            LeaveCriticalSection(&g_cs);
            clear_dr(c, s);
            t_used &= ~(1u << s);
        }
        c->Dr6 &= ~0xFull;
        c->EFlags |= 0x10000;                            // resume flag: run the instruction under the breakpoint
    }
    if (t_rearm >= 0 && !hit) {
        mine = true;
        int i = t_rearm;
        t_rearm = -1;
        plant(g_fn[i]);
    } else if (t_rearm >= 0 && hit) {                    // the step and a return breakpoint at once
        int i = t_rearm;
        t_rearm = -1;
        plant(g_fn[i]);
    }
    return mine ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

// names: the map's address -> name table (scaffold::g_names)
template <class Names>
static void install(const char* spec, const Names& names) {
    std::string s(spec), list = s, out = "calltrace.txt";
    size_t bar = s.find('|');
    if (bar != std::string::npos) {
        list = s.substr(0, bar);
        out = s.substr(bar + 1);
    }
    std::map<std::string, ULONG_PTR> by;
    for (const auto& kv : names) by[kv.second] = kv.first;
    FILE* f = fopen(list.c_str(), "r");
    if (!f) {
        fprintf(stderr, "boot: calltrace: cannot read %s\n", list.c_str());
        return;
    }
    char line[256];
    std::set<ULONG_PTR> seen;
    while (fgets(line, sizeof(line), f)) {
        char* h = strchr(line, '#');
        if (h) *h = 0;
        unsigned long long va = 0;
        long max = 2000;
        char spec[32] = "";
        if (sscanf(line, "%llx %ld %31s", &va, &max, spec) < 1 || !va) continue;
        unsigned moff = 0, mlen = 16;
        if (char* at = strchr(spec, '@')) {   // "<types>@<off>[:<len>]/<ret>": move the suffix out of the types
            char* slash = strchr(at, '/');
            sscanf(at + 1, "%x:%u", &moff, &mlen);
            if (mlen < 1 || mlen > 64) mlen = 16;
            memmove(at, slash ? slash : at + strlen(at), strlen(slash ? slash : at + strlen(at)) + 1);
        }
        char nm[32];
        sprintf(nm, "sub_%llx", va);
        // lifted middleware (--replace-prefix): sub_<va> is a stub that nothing calls, the code that runs is
        // sub_<va>_impl -- trace that one
        auto it = by.find(std::string(nm) + "_impl");
        if (it == by.end()) it = by.find(nm);
        if (it == by.end()) {   // the address table keeps one name per address: an alias like sub_<va>_full / _w5
            std::string pre = std::string(nm) + "_";
            auto lb = by.lower_bound(pre);
            if (lb != by.end() && !lb->first.compare(0, pre.size(), pre)) it = lb;
        }
        if (it == by.end()) {
            fprintf(stderr, "boot: calltrace: %s not in the map\n", nm);
            continue;
        }
        if (!seen.insert(it->second).second) continue;
        Fn fn = {};
        fn.addr = it->second;
        fn.va = va;
        hostcov::release(fn.addr);   // coverage.h (included before this header in boot.cpp)
        fn.byte = *(unsigned char*)fn.addr;
        fn.max = max > 0 ? max : 2000;
        strncpy(fn.spec, spec, 4);
        fn.moff = moff;
        fn.mlen = mlen;
        g_fn.push_back(fn);
    }
    fclose(f);
    std::sort(g_fn.begin(), g_fn.end(), [](const Fn& a, const Fn& b) { return a.addr < b.addr; });
    g_out = fopen(out.c_str(), "w");
    if (!g_out) {
        fprintf(stderr, "boot: calltrace: cannot write %s\n", out.c_str());
        g_fn.clear();
        return;
    }
    InitializeCriticalSection(&g_cs);
    HMODULE m = GetModuleHandleA(NULL);
    g_base = (ULONG_PTR)m;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((char*)m + ((IMAGE_DOS_HEADER*)m)->e_lfanew);
    fprintf(g_out, "CALLTRACE1 base=%llx image=%lx\n", (unsigned long long)g_base, nt->OptionalHeader.SizeOfImage);
    AddVectoredExceptionHandler(1, on_exc);
    for (auto& fn : g_fn) plant(fn);
    fprintf(stderr, "boot: calltrace: %zu functions armed -> %s\n", g_fn.size(), out.c_str());
}
}  // namespace calltrace
