// scaffold/staticinit.h -- run retail's own static initialisers (the CRT tables of the game) in retail order, with
// the stub-skip mode. Scaffolding, NOT game code: stands in for retail's __scrt_common_main_seh (0x1415a8338), which
// runs _initterm_e(__xi_a..__xi_z) and _initterm(__xc_a..__xc_z) before WinMain. Our MSVCRT start-up only runs OUR
// image's own (empty for game code) tables, so a host that needs engine state built by static initialisers (registered
// settings, singletons, factories, Havok class registries, ...) walks retail's tables itself.
//   * CRT-internal slots our CRT already ran are skipped: xi[1] pre_c_initialization, xi[2] local stdio options,
//     xi[3] thread-safe-statics primitives, xc[1] pre_cpp_initialization;
//   * skip mode (default; <PREFIX>_SKIP_MISSING=0 or BOOT_SKIP_MISSING=0 turns it off): a slot whose target is still a
//     trapping stub (per the link map, scaffold::host_map_path()) is skipped and listed, and a STUB HIT inside an
//     initialiser aborts only that initialiser (SEH unwind back to the runner) instead of ending the run;
//   * outside the initialiser phase a STUB HIT prints and exits 3, as the plain trap stubs do.
// Moved here from boot.cpp (host #7), which now includes it.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include "common.h"

extern "C" {
extern char DAT_1417c9400[];   // __xc_a: C++ initializer table (retail .rdata)
extern char DAT_1417df258[];   // __xc_z
extern char DAT_1417df260[];   // __xi_a: C initializer table
extern char DAT_1417df288[];   // __xi_z
void __stub_hit(const char* name, void* ret);   // trapping-stub reporter (stubs/host_trap_stubs.cpp)
extern "C" __declspec(thread) unsigned core1_tlsAllocTag;   // retail TLS +0x768 allocation tag
}

namespace scaffold {
typedef void (*PVFV)();
typedef int (*PIFV)();

static const char* g_tag = "host";                             // message prefix ("boot", "settings", ...)

// ---- trapping-stub addresses + first map names from the link map ----
static std::unordered_set<ULONG_PTR> g_stubs;
static std::unordered_map<ULONG_PTR, std::string> g_names;     // function address -> first map name
static void load_stub_set() {
    std::string map = host_map_path();
    if (const char* bm = getenv("BOOT_MAP")) if (!getenv("HOST_COVERAGE_MAP")) map = bm;
    FILE* f = fopen(map.c_str(), "r");
    if (!f) { fprintf(stderr, "%s: no .map next to the exe (only needed when the build has stubs)\n", g_tag); return; }
    char* base = (char*)GetModuleHandleA(NULL);
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char sec[32], name[512], obj[512], kind[8];
        unsigned long long addr;
        if (sscanf(line, " %31s %511s %llx %7s %511s", sec, name, &addr, kind, obj) != 5) continue;
        if (strncmp(sec, "0001:", 5) || strcmp(kind, "f")) continue;
        ULONG_PTR a = (ULONG_PTR)(base + (addr - 0x140000000ull));
        if (!strncmp(obj, "stubs_", 6)) g_stubs.insert(a);
        if (!strncmp(name, "sub_", 4) && !g_names.count(a)) g_names[a] = name;
    }
    fclose(f);
}
// every map symbol of our image (functions and data), sorted, for "name+offset" in crash reports; loaded on first use
static std::vector<std::pair<ULONG_PTR, std::string>>* g_syms;
static const std::vector<std::pair<ULONG_PTR, std::string>>& all_syms() {
    if (g_syms) return *g_syms;
    g_syms = new std::vector<std::pair<ULONG_PTR, std::string>>();
    std::string map = host_map_path();
    if (const char* bm = getenv("BOOT_MAP")) if (!getenv("HOST_COVERAGE_MAP")) map = bm;
    if (FILE* f = fopen(map.c_str(), "r")) {
        char* base = (char*)GetModuleHandleA(NULL);
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            char sec[32], name[512];
            unsigned long long addr;
            if (sscanf(line, " %31s %511s %llx", sec, name, &addr) != 3 || sec[4] != ':' || addr < 0x140000000ull) continue;
            g_syms->emplace_back((ULONG_PTR)(base + (addr - 0x140000000ull)), name);
        }
        fclose(f);
        std::sort(g_syms->begin(), g_syms->end());
    }
    return *g_syms;
}
static std::string near_sym(const void* p) {   // "sub_x+0x1c" / "vtbl_x+0x8" for an address in our image, else ""
    const auto& s = all_syms();
    auto it = std::upper_bound(s.begin(), s.end(), std::make_pair((ULONG_PTR)p, std::string("\x7f")));
    if (it == s.begin()) return "";
    --it;
    ULONG_PTR off = (ULONG_PTR)p - it->first;
    if (off > 0x100000) return "";
    char b[600];
    snprintf(b, sizeof b, off ? "%s+0x%llx" : "%s", it->second.c_str(), (unsigned long long)off);
    return b;
}
static std::string rva(void* p) {
    auto it = g_names.find((ULONG_PTR)p);
    if (it != g_names.end()) return it->second;
    char b[MAX_PATH + 48];
    HMODULE m = NULL;                                        // outside our image: name the DLL (module+offset)
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)p, &m) && m && m != GetModuleHandleA(NULL)) {
        char path[MAX_PATH];
        DWORD n = GetModuleFileNameA(m, path, MAX_PATH);
        const char* base = n ? strrchr(path, '\\') : NULL;
        snprintf(b, sizeof b, "%s+0x%llx", base ? base + 1 : "?", (unsigned long long)((char*)p - (char*)m));
        return b;
    }
    std::string sym = near_sym(p);    // inside one of our functions / data objects: name+offset
    if (!sym.empty()) {
        snprintf(b, sizeof b, "%s (rva 0x%llx)", sym.c_str(), (unsigned long long)((char*)p - (char*)GetModuleHandleA(NULL)));
        return b;
    }
    snprintf(b, sizeof b, "rva 0x%llx", (unsigned long long)((char*)p - (char*)GetModuleHandleA(NULL)));
    return b;
}

// ---- stub hits inside a static initialiser (skip mode) abort only that initialiser ----
// __stub_hit's first bytes are patched to jump here. Outside the initialiser phase it behaves like the original
// (print + exit 3); inside it, the hit is listed and an SEH exception unwinds back to the initialiser runner.
static bool g_in_init;
static void* g_cur_init;
static std::vector<std::string> g_init_hits;
static const DWORD STUB_EXC = 0xE0B0071Eu;
static void (*g_before_stub_exit)() = NULL;                  // e.g. flush a coverage trace
static void stub_hit_hook(const char* name, void* ret) {
    char* base = (char*)GetModuleHandleA(NULL);
    if (g_in_init) {
        char b[256];
        snprintf(b, sizeof b, "%s (called from rva 0x%llx) in initialiser %s", name,
                 (unsigned long long)((char*)ret - base), rva(g_cur_init).c_str());
        g_init_hits.push_back(b);
        RaiseException(STUB_EXC, 0, 0, NULL);
    }
    // HOST_STUB_CONTINUE=<n> (survey aid): log each distinct missing function once and let its stub return 0, up to
    // n distinct ones -- lists what a path still lacks in one run (everything after the first hit is unreliable)
    if (const char* lim = getenv("HOST_STUB_CONTINUE")) {
        // job threads hit stubs too: the list is shared (a racing push_back crashed in _Emplace_reallocate)
        static SRWLOCK seen_lock = SRWLOCK_INIT;
        struct Lk { Lk() { AcquireSRWLockExclusive(&seen_lock); } ~Lk() { ReleaseSRWLockExclusive(&seen_lock); } } lk;
        static std::vector<std::string> seen;
        for (const std::string& s : seen)
            if (s == name) return;
        bool known = false;
        for (const std::string& s : seen) known = known || s == name;
        if (known || (int)seen.size() < atoi(lim)) {
            if (!known) {
                seen.push_back(name);
                fprintf(stderr, "STUB SKIP #%zu %s (called from rva 0x%llx)\n", seen.size(), name,
                        (unsigned long long)((char*)ret - base));
                fflush(stderr);
            }
            return;   // the stub's own `return 0` runs (__stub_hit is not noreturn, see resolve_undefined.py)
        }
    }
    if (g_before_stub_exit) g_before_stub_exit();
    fprintf(stderr, "STUB HIT %s (called from rva 0x%llx)\n", name, (unsigned long long)((char*)ret - base));
    fflush(stderr);
    fflush(stdout);
    _exit(3);
}
static void patch_stub_hit() {
    unsigned char* p = (unsigned char*)&__stub_hit;
    if (p[0] == 0xE9) p += 5 + *(int*)(p + 1);                 // incremental-link thunk
    unsigned char code[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};   // mov rax, imm64; jmp rax
    void* to = (void*)&stub_hit_hook;
    memcpy(code + 2, &to, 8);
    DWORD old;
    VirtualProtect(p, sizeof code, PAGE_EXECUTE_READWRITE, &old);
    memcpy(p, code, sizeof code);
    VirtualProtect(p, sizeof code, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof code);
}

// ---- retail CRT order: _initterm_e(__xi), _initterm(__xc) ----
static int g_ran, g_skipped, g_crashed, g_stubbed;
static std::vector<std::string> g_skip_list;
static bool skip_missing() {
    const char* e = getenv("BOOT_SKIP_MISSING");
    if (const char* h = getenv("HOST_SKIP_MISSING")) e = h;
    return !e || strcmp(e, "0");
}
static bool trace_inits() { return getenv("BOOT_TRACE") != NULL || getenv("HOST_TRACE_INIT") != NULL; }

static void* g_fault_ip;                            // where the last guarded initialiser faulted
static ULONG_PTR g_fault_rw, g_fault_addr;          // access violation: 0 read / 1 write / 8 execute, and the address
static void* g_fault_ret;                           // [rsp] at the fault: the caller when a NULL/bad pointer was called
static void* g_fault_stack[32];                     // the faulting thread's frames (through the exception dispatcher)
static USHORT g_fault_nstack;
static int fault_filter(EXCEPTION_POINTERS* ep, DWORD* code) {
    *code = ep->ExceptionRecord->ExceptionCode;
    g_fault_ip = ep->ExceptionRecord->ExceptionAddress;
    g_fault_rw = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
    g_fault_addr = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    g_fault_ret = nullptr;
    __try { g_fault_ret = *(void**)ep->ContextRecord->Rsp; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_fault_nstack = RtlCaptureStackBackTrace(0, 32, g_fault_stack, NULL);
    return EXCEPTION_EXECUTE_HANDLER;
}
static int call_guarded(void* fn, DWORD* code) {   // no unwinding objects here (C2712)
    __try { return ((PIFV)fn)(); } __except (fault_filter(GetExceptionInformation(), code)) { return 0; }
}
template <class Fn> static bool run_one(void* fn, size_t idx, const char* table, int* rc) {
    *rc = 0;
    if (!skip_missing()) {                                  // strict: run unguarded, first stop ends the run
        if (trace_inits()) fprintf(stderr, "%s: %s[%zu] %s\n", g_tag, table, idx, rva(fn).c_str());
        *rc = (int)((Fn)fn)();
        ++g_ran;
        return true;
    }
    if (g_stubs.count((ULONG_PTR)fn)) {                     // not reconstructed yet
        ++g_skipped;
        g_skip_list.push_back(rva(fn));
        return false;
    }
    if (trace_inits()) fprintf(stderr, "%s: %s[%zu] %s\n", g_tag, table, idx, rva(fn).c_str());
    DWORD code = 0;
    unsigned tag = core1_tlsAllocTag;                       // an aborted initialiser must not leave its tag set
    g_in_init = true; g_cur_init = fn;
    *rc = call_guarded(fn, &code);
    g_in_init = false;
    core1_tlsAllocTag = tag;
    if (code == STUB_EXC) { ++g_stubbed; return false; }
    if (code) {
        ++g_crashed;
        fprintf(stderr, "%s: INIT CRASH %s[%zu] %s code %08lx at %s (%s %p)\n", g_tag, table, idx, rva(fn).c_str(),
                code, rva(g_fault_ip).c_str(), g_fault_rw == 1 ? "write" : g_fault_rw == 8 ? "exec" : "read",
                (void*)g_fault_addr);
        // a NULL/bad call target, or a fault inside a frameless system/CRT leaf: [rsp] names the caller
        fprintf(stderr, "%s:   called from %s\n", g_tag, rva(g_fault_ret).c_str());
        HMODULE self = GetModuleHandleA(NULL);
        size_t img = ((IMAGE_NT_HEADERS*)((char*)self + ((IMAGE_DOS_HEADER*)self)->e_lfanew))->OptionalHeader.SizeOfImage;
        for (USHORT i = 0; i < g_fault_nstack; ++i)          // our frames under the fault (skips system/CRT ones)
            if ((char*)g_fault_stack[i] >= (char*)self && (char*)g_fault_stack[i] < (char*)self + img)
                fprintf(stderr, "%s:   frame %s\n", g_tag, rva(g_fault_stack[i]).c_str());
        return false;
    }
    ++g_ran;
    return true;
}

// Prepare (map + stub hook) and run both tables. Returns false only when an xi entry reports failure.
static bool run_retail_initializers() {
    if (g_names.empty()) load_stub_set();
    patch_stub_hit();
    void** xi_a = (void**)DAT_1417df260;
    void** xi_z = (void**)DAT_1417df288;
    for (void** p = xi_a; p < xi_z; ++p) {
        size_t i = p - xi_a;
        if (!*p || (i >= 1 && i <= 3)) continue;           // null, or CRT internals our CRT already ran
        int rc = 0;
        if (run_one<PIFV>(*p, i, "xi", &rc) && rc) { fprintf(stderr, "%s: xi[%zu] failed %d\n", g_tag, i, rc); return false; }
    }
    void** xc_a = (void**)DAT_1417c9400;
    void** xc_z = (void**)DAT_1417df258;
    for (void** p = xc_a; p < xc_z; ++p) {
        size_t i = p - xc_a;
        if (!*p || i == 1) continue;                        // null, or pre_cpp_initialization (CRT internal)
        int rc = 0;
        run_one<int (*)()>((void*)*p, i, "xc", &rc);        // _initterm ignores the result (void(*)())
    }
    fprintf(stderr, "%s: static initialisers: %d ran, %d skipped (not reconstructed), %d stopped at a stub, "
            "%d crashed (of %zu slots)\n", g_tag, g_ran, g_skipped, g_stubbed, g_crashed,
            (size_t)(xc_z - xc_a) + (size_t)(xi_z - xi_a));
    const char* out = getenv("HOST_SKIPPED");
    if (!out) out = getenv("BOOT_SKIPPED");
    if (out) {
        if (FILE* f = fopen(out, "w")) {
            for (auto& s : g_skip_list) fprintf(f, "MISSING-INIT %s\n", s.c_str());
            for (auto& s : g_init_hits) fprintf(f, "INIT-STUB %s\n", s.c_str());
            fclose(f);
        }
    }
    return true;
}
}  // namespace scaffold
