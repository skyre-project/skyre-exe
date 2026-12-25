// coverage.h -- runtime function coverage for the runnable hosts (measurement scaffolding, not game code).
//
// Enabled only when HOST_COVERAGE=<out.txt> and HOST_COVERAGE_MAP=<link map of THIS exe> are set. Before
// main runs, every reconstructed function listed in the map (sub_<va> from a non-stub object) gets an int3
// on its first byte; a vectored exception handler records the function the first time it is entered,
// restores the original byte and resumes, so each function traps at most once. At exit the names of all
// functions entered are written to <out.txt> (one per line; /OPT:ICF-folded aliases sharing a body are
// all listed). Include this header in exactly one TU of the host.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <malloc.h>

namespace hostcov {
// order/ms/tid: the first-hit timeline, written to <out>.order (format below) for tools/capture/orderdiff.py, which
// aligns it with the retail capture's coverage.txt (first-hit order + ms since WinMain)
struct Site { unsigned char orig; bool hit; std::vector<std::string> names; unsigned order; unsigned long long ms; DWORD tid; };
static std::unordered_map<ULONG_PTR, Site>* g_sites;
static CRITICAL_SECTION g_cs;
static const char* g_out;
static unsigned g_order;
static unsigned long long g_winmain_ms;        // set by mark_winmain(): times are written relative to it, like retail
static unsigned long long now_ms() { return GetTickCount64(); }
static DWORD g_main_tid_hint = GetCurrentThreadId();   // the thread running the static initialisers = main
static bool g_heapcheck, g_heap_bad;
static const Site* g_last[8];                          // the most recent first hits (for the heap-check report)
static void mark_winmain() { g_winmain_ms = now_ms(); }

static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    ULONG_PTR a = (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress;
    auto it = g_sites->find(a);
    if (it == g_sites->end()) return EXCEPTION_CONTINUE_SEARCH;
    EnterCriticalSection(&g_cs);
    if (!it->second.hit) {                       // first entry: restore the byte (another thread may race here)
        it->second.hit = true;
        it->second.order = ++g_order;
        it->second.ms = now_ms();
        it->second.tid = GetCurrentThreadId();
        // HOST_HEAPCHECK=1: validate the CRT heap at every first hit and report the first function entered after
        // it went bad -- the corrupting write happened since the previous hit (a page-heap substitute that needs
        // no system setting). Slow: every first hit walks the heap.
        if (g_heapcheck && !g_heap_bad && !HeapValidate((HANDLE)_get_heap_handle(), 0, NULL)) {
            g_heap_bad = true;
            fprintf(stderr, "coverage: HEAP CORRUPT before entering %s (hit #%u, tid %lu); previous hits:\n",
                    it->second.names[0].c_str(), it->second.order, it->second.tid);
            for (int k = 0; k < 8; ++k)
                if (g_last[k]) fprintf(stderr, "coverage:   #%u %s (tid %lu)\n", g_last[k]->order,
                                       g_last[k]->names[0].c_str(), g_last[k]->tid);
            fflush(stderr);
        }
        for (int k = 7; k > 0; --k) g_last[k] = g_last[k - 1];
        g_last[0] = &it->second;
        *(unsigned char*)a = it->second.orig;
        FlushInstructionCache(GetCurrentProcess(), (void*)a, 1);
    }
    LeaveCriticalSection(&g_cs);
    ep->ContextRecord->Rip = a;                  // re-execute the original first instruction
    return EXCEPTION_CONTINUE_EXECUTION;
}

// release(addr): another int3 hook of the host (hold / exit-at / coc frame counter / calltrace) is about to arm the same
// function start. Give the byte back first -- that hook would save OUR int3 as "the original byte" and spin on it for
// ever (2026-11-19: the coc frame counter sub_1409581e0) -- and count the function as entered (those hooks sit on
// functions the run is known to enter).
static void release(ULONG_PTR a) {
    if (!g_sites) return;
    auto it = g_sites->find(a);
    if (it == g_sites->end()) return;
    EnterCriticalSection(&g_cs);
    if (!it->second.hit) {
        it->second.hit = true;
        it->second.order = ++g_order;
        it->second.ms = now_ms();
        it->second.tid = GetCurrentThreadId();
        *(unsigned char*)a = it->second.orig;
        FlushInstructionCache(GetCurrentProcess(), (void*)a, 1);
    }
    LeaveCriticalSection(&g_cs);
}

static void dump();

static LONG WINAPI on_unhandled(EXCEPTION_POINTERS* ep) {
    char* base = (char*)GetModuleHandleA(NULL);
    fprintf(stderr, "coverage: unhandled 0x%08lx at rva 0x%llx (rsp-ret rva 0x%llx)\n", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)((char*)ep->ExceptionRecord->ExceptionAddress - base),
            (unsigned long long)(*(char**)ep->ContextRecord->Rsp - base));
    {
        const CONTEXT& c = *ep->ContextRecord;
        fprintf(stderr, "  rax=%llx rbx=%llx rcx=%llx rdx=%llx rbp=%llx rsi=%llx rdi=%llx r8=%llx rsp=%llx\n",
                c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rbp, c.Rsi, c.Rdi, c.R8, c.Rsp);
        if (ep->ExceptionRecord->NumberParameters >= 2)
            fprintf(stderr, "  access %s address 0x%llx\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
        void** tlsarr = (void**)__readgsqword(0x58);
        fprintf(stderr, "  TEB TLS array %p: [0]=%p [1]=%p\n", (void*)tlsarr, tlsarr ? tlsarr[0] : 0, tlsarr ? tlsarr[1] : 0);
    }
    CONTEXT ctx = *ep->ContextRecord;
    for (int i = 0; i < 24 && ctx.Rip; ++i) {                // unwind: one "#nn rva" line per frame
        DWORD64 img = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &img, NULL);
        fprintf(stderr, "  #%02d rva 0x%llx\n", i, (unsigned long long)(ctx.Rip - (DWORD64)base));
        if (!rf) { ctx.Rip = *(DWORD64*)ctx.Rsp; ctx.Rsp += 8; continue; }
        void* hd = NULL; DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, rf, &ctx, &hd, &est, NULL);
    }
    fflush(stderr);
    if (g_sites) dump();                                        // keep the timeline of a run that crashes
    return EXCEPTION_CONTINUE_SEARCH;
}

static void dump_order() {
    // "<name> <order> <ms since WinMain (signed; negative = static initialisers)> <tid>", hit order
    std::string p = std::string(g_out) + ".order";
    FILE* f = fopen(p.c_str(), "w");
    if (!f) return;
    std::vector<const Site*> hits;
    for (auto& kv : *g_sites)
        if (kv.second.hit) hits.push_back(&kv.second);
    std::sort(hits.begin(), hits.end(), [](const Site* a, const Site* b) { return a->order < b->order; });
    fprintf(f, "# hostcov order v1 winmain_marked=%d main_tid=%lu\n", g_winmain_ms ? 1 : 0, g_main_tid_hint);
    for (const Site* s : hits)
        fprintf(f, "%s %u %lld %lu\n", s->names[0].c_str(), s->order,
                g_winmain_ms ? (long long)(s->ms - g_winmain_ms) : (long long)s->ms, s->tid);
    fclose(f);
}

static void dump() {
    FILE* f = fopen(g_out, "w");
    if (!f) return;
    for (auto& kv : *g_sites)
        if (kv.second.hit)
            for (auto& n : kv.second.names) fprintf(f, "%s\n", n.c_str());
    fclose(f);
    dump_order();
}

struct Init {
    Init() {
        g_out = getenv("HOST_COVERAGE");
        const char* map = getenv("HOST_COVERAGE_MAP");
        if (!g_out || !map) return;
        FILE* f = fopen(map, "r");
        if (!f) { fprintf(stderr, "coverage: cannot open map %s\n", map); return; }
        g_sites = new std::unordered_map<ULONG_PTR, Site>();
        g_heapcheck = getenv("HOST_HEAPCHECK") != NULL;
        InitializeCriticalSection(&g_cs);
        char* base = (char*)GetModuleHandleA(NULL);
        unsigned long long pref = 0x140000000ull;
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            char sec[32], name[512], obj[512], kind[8];
            unsigned long long addr;
            // " 0001:00053cb8       sub_140ed57d0              0000000140054cb8 f   bsr18_sub_140ed57d0.obj"
            if (sscanf(line, " %31s %511s %llx %7s %511s", sec, name, &addr, kind, obj) != 5) continue;
            if (strncmp(sec, "0001:", 5) || strcmp(kind, "f") || strncmp(name, "sub_", 4) || strlen(name) != 13) continue;
            if (!strncmp(obj, "stubs_", 6) || strchr(obj, ':')) continue;          // trap stubs, CRT/lib members
            ULONG_PTR a = (ULONG_PTR)(base + (addr - pref));
            Site& s = (*g_sites)[a];
            s.names.push_back(name);
        }
        fclose(f);
        for (auto& kv : *g_sites) {
            DWORD old;
            VirtualProtect((void*)kv.first, 1, PAGE_EXECUTE_READWRITE, &old);
            kv.second.orig = *(unsigned char*)kv.first;
            kv.second.hit = false;
            *(unsigned char*)kv.first = 0xCC;
        }
        FlushInstructionCache(GetCurrentProcess(), NULL, 0);
        AddVectoredExceptionHandler(1, on_exc);
        SetUnhandledExceptionFilter(on_unhandled);
        atexit(dump);
        // HOST_COVERAGE_AT=<sec>: also write the files after <sec> seconds (a host idling in its main loop never
        // reaches atexit; compare that snapshot with retail's settled-menu set)
        if (const char* at = getenv("HOST_COVERAGE_AT"))
            if (DWORD sec = (DWORD)atoi(at)) {
                HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
                    Sleep((DWORD)(ULONG_PTR)p * 1000);
                    EnterCriticalSection(&g_cs);
                    dump();
                    LeaveCriticalSection(&g_cs);
                    fprintf(stderr, "coverage: snapshot written\n");
                    return 0;
                }, (void*)(ULONG_PTR)sec, 0, nullptr);
                if (t) CloseHandle(t);
            }
        fprintf(stderr, "coverage: %zu function entries armed\n", g_sites->size());
    }
};
#pragma warning(suppress : 4073)
#pragma init_seg(lib)
static Init g_init;
}  // namespace hostcov
