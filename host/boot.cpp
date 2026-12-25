// boot.cpp -- runnable host #7: drive the REAL Skyrim startup (WinMain sub_140651300 -> main init sub_140652ab0
// -> ... -> window creation sub_141007b70 -> CreateWindowExA) from the reconstructed sources.
//
// Thin scaffolding, NOT Bethesda code. Retail's entry is WinMainCRTStartup (0x1415a8324) -> __scrt_common_main_seh
// (0x1415a8338, reconstructed as sub_1415a8338). That function runs, before WinMain:
//   * _initterm_e over the C initializer table __xi_a..__xi_z (DAT_1417df260..DAT_1417df288):
//       [1] sub_1415a8240 pre_c_initialization, [2] sub_1415a82f8 (local stdio options), [3] sub_1415a7948
//       (thread-safe-statics primitives) -- CRT internals OUR CRT has already done for this image -- and
//       [4] sub_1415b9d80, a game-side entry (legacy printf/scanf option bits);
//   * _initterm over the C++ initializer table __xc_a..__xc_z (DAT_1417c9400..DAT_1417df258, 11,210 entries):
//       [1] sub_1415a8308 pre_cpp_initialization (CRT internal, already done by ours), then every static
//       initialiser of the game in retail order;
//   * the dynamic-TLS init callback (retail has none for game code);
//   * WinMain(0x140000000, NULL, <command line after the program name>, <STARTUPINFO wShowWindow or SW_SHOWDEFAULT>).
// Our MSVCRT start-up only runs OUR image's own (empty for game code) __xc tables, so this host walks retail's
// tables itself -- exactly the order retail's CRT uses -- and then calls the reconstructed WinMain.
//
// Host-only pieces (all scaffolding; the static-initialiser runner + stub-skip mode live in scaffold/staticinit.h,
// the IAT redirection in scaffold/iat.h):
//   * the CRT-internal slots above are skipped (ours already ran the equivalent);
//   * BOOT_SKIP_MISSING=1 (default): a table slot whose target is still a trapping stub (per the link map in
//     HOST_COVERAGE_MAP) is skipped and listed instead of stopping the run on the first missing initialiser;
//     BOOT_SKIP_MISSING=0 stops at it like any other STUB HIT;
//   * CreateWindowExA is reached through our own IAT slot, which the host points at a logging wrapper (the wrapper
//     calls the real export via GetProcAddress, not the IAT). Reaching it is this host's milestone: it prints
//     "BOOT MILESTONE" with the arguments and the returned HWND and exits 0 (BOOT_CONTINUE=1 keeps running);
//   * SetUnhandledExceptionFilter from game code is recorded but the host's crash reporter (coverage.h) stays
//     installed, so a crash still prints registers + the symbolised stack.
// Usage (from the game folder, so relative paths like Data\ and Skyrim.ini resolve as for the real exe):
//   HOST_COVERAGE=<out.txt> HOST_COVERAGE_MAP=<abs path of decomp\build\boot.map> boot.exe [game command line]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <tlhelp32.h>
#include <signal.h>
#include <exception>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered + crash report
#include "scaffold/iat.h"
#include "scaffold/staticinit.h"
#include "scaffold/d3dtrace.h"   // BOOT_D3DTRACE=<n>: per-Present D3D11 draw/RT/viewport/clear stats
#include "scaffold/logfile.h"    // boot_log.txt when the game is started without a console
#include "scaffold/snapshot.h"   // HOST_SNAP_DIR=<dir>: SKCAPSNP state snapshots at WinMain entry + CreateWindowExA
#include "scaffold/inputscript.h"   // BOOT_INPUT=<script>[@N]: scripted DirectInput/XInput input + console commands
#include "scaffold/mute.h"     // BOOT_MUTE=1 (also the capture proxy's `mute = 1`)
#include "scaffold/xa2trace.h" // BOOT_XA2TRACE=<file>: what the game hands XAudio2 (also the capture proxy's `xa2trace`)
#include "scaffold/d3dshot.h"   // BOOT_SHOT=<path>@<sec>[,<sec>...]: PNG screenshots of the presented frame
#include <algorithm>
#include "scaffold/d3ddebug.h"     // BOOT_D3DDEBUG=1: D3D11 debug layer messages (needs Windows "Graphics Tools")
#include "scaffold/introspect.h"   // crash reports name each register / stack value (+ BOOT_GUARDHEAP=1, scaffold/guardheap.h)
#include "scaffold/handlecheck.h"   // BOOT_HANDLECHECK=1[,<ms>]: scan the ref handle table for corrupted entries
#include "scaffold/calltrace.h"   // BOOT_CALLTRACE=<list>[|<out>]: calls with arguments and results, for calldiff.py
#include <string>
#include "global_names.h"  // global names

extern "C" {
long long sub_140651300(void* hInstance, void* hPrevInstance, char* cmdLine, int nShowCmd);   // WinMain
int resolve_unlinked_imports();   // initdata/import_thunks.cpp (gen_import_thunks.py)
}

namespace boot {
namespace lifthits { static void dump(const char* why); }   // BOOT_LIFTED hit map, defined below
using scaffold::rva;
static HWND g_hwnd;          // the game's first window (BOOT_PEEK)
static DWORD g_main_tid;     // the thread that runs WinMain (BOOT_PEEK samples it)

typedef HWND(WINAPI* CreateWindowExA_t)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
static DWORD g_game_tid;   // the thread that creates the game window = the game's main thread (message loop)
static HWND WINAPI create_window_ex_a(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                                      HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    if (!g_game_tid) g_game_tid = GetCurrentThreadId();
    CreateWindowExA_t real = (CreateWindowExA_t)GetProcAddress(GetModuleHandleA("user32.dll"), "CreateWindowExA");
    void* caller = _ReturnAddress();
    // reported before the real call too: the window procedure runs inside it (WM_NCCREATE/WM_CREATE/...)
    fprintf(stderr, "boot: CreateWindowExA entered (called from rva 0x%llx)\n",
            (unsigned long long)((char*)caller - (char*)GetModuleHandleA(NULL)));
    {   // checkpoint 2 = first CreateWindowExA, taken before the real call like tools/capture does
        char extra[512];
        _snprintf_s(extra, _TRUNCATE, "caller_rva=0x%llx\nclass=%s\ntitle=%s\n",
                    (unsigned long long)((char*)caller - (char*)GetModuleHandleA(NULL)),
                    IS_INTRESOURCE(cls) ? "#atom" : cls, title ? title : "");
        hostsnap::write(2, "first CreateWindowExA", "cp2_createwindow.snap", extra);
    }
    HWND hwnd = real(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    if (!g_hwnd) g_hwnd = hwnd;
    fprintf(stderr, "BOOT MILESTONE: CreateWindowExA reached (called from rva 0x%llx) class=\"%s\" title=\"%s\" "
            "style=%08lx exstyle=%08lx pos=%d,%d size=%dx%d -> hwnd=%p (err %lu)\n",
            (unsigned long long)((char*)caller - (char*)GetModuleHandleA(NULL)),
            IS_INTRESOURCE(cls) ? "#atom" : cls, title ? title : "", style, ex, x, y, w, h, (void*)hwnd,
            hwnd ? 0ul : GetLastError());
    fflush(stderr);
    if (const char* show = getenv("BOOT_SHOW")) {
        // viewing aid (scaffolding): show the game's window and pump its messages through the game's own window
        // procedure for BOOT_SHOW seconds (default 15), then exit like the milestone path
        DWORD ms = (DWORD)(atoi(show) > 0 ? atoi(show) : 15) * 1000, t0 = GetTickCount();
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
        MSG msg;
        while (GetTickCount() - t0 < ms && IsWindow(hwnd)) {
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            Sleep(10);
        }
        fprintf(stderr, "boot: BOOT_SHOW done (%lu ms)\n", GetTickCount() - t0);
        fflush(stderr);
        _exit(hwnd ? 0 : 4);
    }
    if (!getenv("BOOT_CONTINUE")) {
        if (hostcov::g_sites && hostcov::g_out) hostcov::dump();   // _exit skips the atexit trace writer
        lifthits::dump("exit");
        _exit(hwnd ? 0 : 4);
    }
    return hwnd;
}

static LPTOP_LEVEL_EXCEPTION_FILTER g_game_filter;
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI set_uef(LPTOP_LEVEL_EXCEPTION_FILTER f) {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = g_game_filter;
    g_game_filter = f;                       // recorded, not installed: the host's crash reporter stays in place
    fprintf(stderr, "boot: game SetUnhandledExceptionFilter(%s) recorded (host reporter kept)\n", rva((void*)f).c_str());
    return prev;
}
// ---- scaffolding: BOOT_TRACE_FILES=1 logs every CreateFileA of the game (path, access, disposition, result) ----
static HANDLE WINAPI trace_create_file_a(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                         DWORD flags, HANDLE tmpl) {
    typedef HANDLE(WINAPI * CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    static CreateFileA_t real = (CreateFileA_t)GetProcAddress(GetModuleHandleA("kernel32.dll"), "CreateFileA");
    HANDLE h = real(name, access, share, sa, disp, flags, tmpl);   // not via our IAT (redirected to here)
    DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    fprintf(stderr, "boot: CreateFileA(\"%s\", acc %08lx, disp %lu) from %s -> %s (err %lu)\n", name ? name : "(null)",
            access, disp, rva(_ReturnAddress()).c_str(), h == INVALID_HANDLE_VALUE ? "FAIL" : "ok", err);
    if (const char* want = getenv("BOOT_TRACE_STACK"))      // e.g. BOOT_TRACE_STACK=.ccc: who opens it
        if (name && strstr(name, want)) {
            void* frames[24];
            USHORT n = RtlCaptureStackBackTrace(1, 24, frames, NULL);
            for (USHORT i = 0; i < n; ++i) fprintf(stderr, "boot:   #%02u %s\n", i, rva(frames[i]).c_str());
        }
    SetLastError(err);
    return h;
}
// ---- scaffolding: BOOT_VEH=1 logs first-chance exceptions (faults the crash filter never sees: inside DLLs that
// catch and re-raise, fast-fail, stack overflow) with the faulting rva, the access and the return address at [rsp] ----
// walk a thread's stack from a context with the unwind data of every module (ours, system DLLs), up to n frames
static void print_stack(CONTEXT c, int n) {
    for (int k = 0; k < n && c.Rip; ++k) {
        DWORD64 img = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &img, NULL);
        if (!fn) { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; }   // leaf
        else {
            void* hd; DWORD64 est;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, fn, &c, &hd, &est, NULL);
        }
        if (c.Rip) fprintf(stderr, "boot:   #%02d %s\n", k, rva((void*)c.Rip).c_str());
    }
}
// ---- crash reporting for the deaths that bypass the VEH: abort() / std::terminate (an unhandled C++ exception) and
// the CRT invalid-parameter handler (strcpy_s overflow ...) end in __fastfail -> exit 0xC0000409 with an empty log
// (Dragonsreach, 2026-11-02). Each prints the stack of the dying thread first ----
static void fatal_report(const char* why) {
    CONTEXT c;
    RtlCaptureContext(&c);
    fprintf(stderr, "boot: FATAL %s (thread %lu)\n", why, GetCurrentThreadId());
    print_stack(c, 24);
    fflush(stderr);
    lifthits::dump("fatal");
}
static void __cdecl on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    fatal_report("CRT invalid parameter");
}
static void __cdecl on_sigabrt(int) { fatal_report("abort()"); }
static void __cdecl on_terminate() { fatal_report("std::terminate (unhandled C++ exception?)"); abort(); }
// ---- debugging aid: host_watch(addr) arms a hardware write watchpoint (DR0, 8 bytes) on the calling thread; every
// write to it is logged with the writing instruction's rva and stack. Call it from a temporary line in the code under
// investigation (needs BOOT_VEH=1: the handler below arms DR0 from the exception context and reports the hits) ----
static const DWORD HOST_WATCH_CODE = 0xE0574348;      // "WCH": raised by host_watch to reach the handler
extern "C" void host_watch(void* addr) {
    ULONG_PTR a = (ULONG_PTR)addr;
    RaiseException(HOST_WATCH_CODE, 0, 1, &a);
}
// asm2cpp variants link a2c_lastva (a2c_link.py); in a plain build it falls back to this zero
extern "C" volatile unsigned long long a2c_lastva_none = 0;
extern "C" volatile unsigned long long a2c_lastva;
#pragma comment(linker, "/alternatename:a2c_lastva=a2c_lastva_none")
// ---- debugging aid: BOOT_LIFTED=<file> -- which LIFTED (asm2cpp-translated) functions this run entered. Every entry
// stub sets a2c_hit_flags[i] (asm2cpp.stubs_asm); the hit VAs go to <file> (one hex VA per line, rewritten at every
// dump) at exit, the exit-at milestone and on a crash, plus a "boot: lifted hit" count line. Classify with
// project-internal tooling (middleware / no source of ours / replace list). Plain builds link the zero fallbacks.
extern "C" unsigned char a2c_hit_flags_none[1] = {0};
extern "C" const unsigned a2c_hit_n_none = 0;
extern "C" const unsigned long long a2c_hit_vas_none[1] = {0};
extern "C" unsigned char a2c_hit_flags[];
extern "C" const unsigned a2c_hit_n;
extern "C" const unsigned long long a2c_hit_vas[];
#pragma comment(linker, "/alternatename:a2c_hit_flags=a2c_hit_flags_none")
#pragma comment(linker, "/alternatename:a2c_hit_n=a2c_hit_n_none")
#pragma comment(linker, "/alternatename:a2c_hit_vas=a2c_hit_vas_none")
namespace lifthits {
static void dump(const char* why) {
    static const char* env = getenv("BOOT_LIFTED");
    if (!env || !a2c_hit_n) return;
    // "{pid}" in the path becomes the process id: parallel ladder runs each keep their own list
    static char path[MAX_PATH];
    if (!path[0]) {
        std::string p = env;
        size_t at = p.find("{pid}");
        if (at != std::string::npos) p.replace(at, 5, std::to_string(GetCurrentProcessId()));
        strncpy_s(path, p.c_str(), _TRUNCATE);
    }
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    unsigned hit = 0;
    if (FILE* f = fopen(path, "w")) {
        for (unsigned i = 0; i < a2c_hit_n; ++i)
            if (a2c_hit_flags[i]) { fprintf(f, "%llx\n", a2c_hit_vas[i]); ++hit; }
        fclose(f);
    }
    fprintf(stderr, "boot: lifted hit %u / %u linked translations (%s) -> %s\n", hit, a2c_hit_n, why, path);
    fflush(stderr);
    ReleaseSRWLockExclusive(&lock);
}
}  // namespace lifthits
static LONG CALLBACK first_chance(EXCEPTION_POINTERS* ep) {
    static volatile LONG n = 0, hits = 0;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == HOST_WATCH_CODE) {
        CONTEXT* c = ep->ContextRecord;
        c->Dr0 = ep->ExceptionRecord->ExceptionInformation[0];
        c->Dr7 = (c->Dr7 & ~0xF0003ull) | 1 | (1ull << 16) | (2ull << 18);   // L0, R/W0 = write, LEN0 = 8 bytes
        fprintf(stderr, "boot: watch armed on %p\n", (void*)c->Dr0);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (ep->ContextRecord->Dr6 & 1)) {
        CONTEXT* c = ep->ContextRecord;
        if (InterlockedIncrement(&hits) <= 40) {
            fprintf(stderr, "boot: watch hit #%ld: %p now %llx, written by %s\n", hits, (void*)c->Dr0,
                    *(unsigned long long*)c->Dr0, rva(ep->ExceptionRecord->ExceptionAddress).c_str());
            print_stack(*c, 6);
            fflush(stderr);
        }
        c->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // thread naming (MS_VC_EXCEPTION) is informational and continuable: retail raises it inside a __try, which
    // asm2cpp translations do not reproduce -- continue here so it never reaches the unhandled-exception path
    if (code == 0x406D1388)
        return EXCEPTION_CONTINUE_EXECUTION;
    if (code == 0xE06D7363 || code == 0x40010006 || code == 0x4001000A)
        return EXCEPTION_CONTINUE_SEARCH;              // C++ throw, debug print
    if (code == EXCEPTION_BREAKPOINT && hostcov::g_sites)
        return EXCEPTION_CONTINUE_SEARCH;              // coverage int3s (HOST_COVERAGE), handled by hostcov
    const LONG me = InterlockedIncrement(&n);   // this report's index (n itself races ahead when threads fault together)
    if (me > 20) return EXCEPTION_CONTINUE_SEARCH;
    // one report at a time: several job threads often fault together, and interleaved output (with the process
    // dying under the first one) lost every stack -- the first reporter finishes, the others queue behind it
    static SRWLOCK report_lock = SRWLOCK_INIT;
    struct Hold { Hold() { AcquireSRWLockExclusive(&report_lock); } ~Hold() { ReleaseSRWLockExclusive(&report_lock); } } hold;
    const ULONG_PTR* info = ep->ExceptionRecord->ExceptionInformation;
    fprintf(stderr, "boot: VEH exception %08lx at %s (thread %lu)", code, rva(ep->ExceptionRecord->ExceptionAddress).c_str(),
            GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        fprintf(stderr, " %s %p (%s)", info[0] == 0 ? "read" : info[0] == 1 ? "write" : "exec", (void*)info[1],
                rva((void*)info[1]).c_str());       // the faulting data address as an image rva too, when it is one
    fprintf(stderr, " [rsp]=%s base=%p\n", rva(*(void**)ep->ContextRecord->Rsp).c_str(), (void*)GetModuleHandleW(NULL));
    if (me == 1 && code == EXCEPTION_ACCESS_VIOLATION) lifthits::dump("crash");
    if (me <= 3) {
        const CONTEXT* c = ep->ContextRecord;
        fprintf(stderr, "boot:   rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx\n"
                        "boot:   r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
                c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13,
                c->R14, c->R15);
        // the objects in rcx / rbx (usually `this` and a container slot): 8 qwords each, image addresses as rvas
        const unsigned long long objs[2] = {c->Rcx, c->Rbx};
        for (int k = 0; k < 2; ++k) {
            unsigned long long q[8];
            // VirtualQuery, not IsBadReadPtr: that one probes by faulting, and this handler would log every probe
            MEMORY_BASIC_INFORMATION mi;
            if (!objs[k] || !VirtualQuery((const void*)objs[k], &mi, sizeof mi) || mi.State != MEM_COMMIT ||
                (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                objs[k] + sizeof q > (unsigned long long)mi.BaseAddress + mi.RegionSize)
                continue;
            memcpy(q, (const void*)objs[k], sizeof q);
            fprintf(stderr, "boot:   [%s]:", k ? "rbx" : "rcx");
            for (int i = 0; i < 8; ++i) fprintf(stderr, " %s", rva((void*)q[i]).c_str());
            fprintf(stderr, "\n");
        }
        print_stack(*c, 40);   // translated/native mixes nest deeply (a2c_call frames)
        // what the faulting address and every register / stack value is (scaffold/introspect.h)
        auto nsym = [](const void* p) { return scaffold::near_sym(p); };
        auto nm = [](void* p) { return rva(p); };
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            std::string fa = introspect::describe(info[1], nsym);
            if (!fa.empty()) fprintf(stderr, "boot:   fault address %p: %s\n", (void*)info[1], fa.c_str());
            if (guardheap::owns((void*)info[1])) guardheap::print_block((void*)info[1], nm, stderr);
            heaplog::freeze(stderr);
            heaplog::print_block(info[1], nm, stderr);
        }
        introspect::report(c, nsym, nm, stderr);
        // asm2cpp translations generated with --trace-va record the retail VA of each instruction they execute
        if (a2c_lastva)
            fprintf(stderr, "boot:   a2c_lastva=%llx (retail instruction last executed by a traced translation)\n",
                    a2c_lastva);
    }
    fflush(stderr);
    // BOOT_VEH_HALT=1 (debugging aid): park the faulting thread after its report instead of letting the exception
    // travel on -- a frame handler or a second thread's crash otherwise kills the process mid-report
    static int halt = -1;
    if (halt < 0) halt = getenv("BOOT_VEH_HALT") != nullptr;
    if (halt && code == EXCEPTION_ACCESS_VIOLATION) {
        ReleaseSRWLockExclusive(&report_lock);   // let the next faulting thread report; this one never returns
        for (;;) Sleep(INFINITE);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static __declspec(noinline) void print_frame(int i, void* address) { fprintf(stderr, "  #%02d %s\n", i, rva(address).c_str()); }
// the call stack, innermost first: addresses only (tools/where.py turns them into functions)
static void print_stack(CONTEXT ctx) {
    __try {
        for (int i = 0; i < 32 && ctx.Rip; ++i) {
            print_frame(i, (void*)ctx.Rip);
            DWORD64 img = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &img, NULL);
            if (!rf) {                                      // a leaf function: the return address is on top of the stack
                ctx.Rip = *(DWORD64*)ctx.Rsp;
                ctx.Rsp += 8;
                continue;
            }
            void* handlerData = NULL;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, ctx.Rip, rf, &ctx, &handlerData, &frame, NULL);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "  (the stack is damaged from here on)\n");
    }
}
// ---- crash classification (harness): the VEH above sees FIRST-chance exceptions, including faults a __try / SEH
// frame handles (the process goes on). An exception no frame handles reaches the top-level filter: this one prints
// "boot: UNHANDLED exception <code> at <site> (thread N)" -- a real crash -- and
// passes it on (EXCEPTION_CONTINUE_SEARCH: the process dies as before). Installed through the real kernel32 export
// (the game's own SetUnhandledExceptionFilter calls are only recorded, set_uef above) ----
static LONG WINAPI host_unhandled(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    fprintf(stderr, "boot: UNHANDLED exception %08lx at %s (thread %lu)", er->ExceptionCode,
            rva(er->ExceptionAddress).c_str(), GetCurrentThreadId());
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        fprintf(stderr, " %s %p", er->ExceptionInformation[0] == 0 ? "read" : er->ExceptionInformation[0] == 1 ? "write"
                                                                                                             : "exec",
                (void*)er->ExceptionInformation[1]);
    fprintf(stderr, "\n");
    print_stack(*ep->ContextRecord);
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
// harness self-test (opt-in): BOOT_TEST_CRASH=<ms> -- a host thread writes to address 0 after <ms> ms, unguarded, so
// the crash path (VEH line, UNHANDLED line, process exit code) can be checked end to end
static DWORD WINAPI test_crash_thread(void* p) {
    Sleep((DWORD)(ULONG_PTR)p);
    fprintf(stderr, "boot: BOOT_TEST_CRASH: writing to address 0 now\n");
    *(volatile int*)nullptr = 1;
    return 0;
}
// ---- scaffolding (opt-in, NOT retail behaviour): BOOT_HOLD=sub_<wait>@sub_<signal>[:<timeout ms>][;...] -- reproduce
// retail thread orders our host loses. The first time any thread enters sub_<wait> it is held until some thread has
// RETURNED from its first call of sub_<signal> (or the timeout passes, default 10000 ms). Done with one-shot int3s:
// on sub_<signal>'s entry the return address gets an int3; that one firing sets the signal. Examples:
//  * 2026-10-26 retail capture: the movie thread creates its first forms (sub_14031b830) ~60 ms BEFORE the init thread
//    builds TESDataHandler (sub_1401b6290); our init thread is faster, so BOOT_HOLD=sub_1401b6290@sub_14031b830
//  * 2026-11-25 (always added when BOOT_HOLD is set, BOOT_HOLD_FRAME=0 leaves it out): while the start-up loads the data
//    (sub_140654030, under the loading freeze) the JobListManager worker draws the MistMenu (sub_1406e4c20); that frame
//    binds the first vertex shader ever. The worker is a below-normal thread: on a saturated machine it stays Ready for
//    2.5 s and more until the scheduler boosts it, and the end of the freeze (sub_14060e9c0) does not wait for a worker
//    that has not started (its "done" event is still set). Retail loads for 7-8 s there, ours for 3.2-5.7 s; when the
//    load wins, the main thread's first MistMenu draw reads the null DAT_1420cff48 (sub_141010de0+0x40f). Retail dies at
//    the same point (c0000005) with the worker suspended. Waiting for the worker's first sub_14060e960 (its loop test,
//    no other caller) is enough: from there on the end of the freeze drains its frame.
namespace hold {
struct Pair {
    ULONG_PTR wait, sig, ret;
    unsigned char wait_b, sig_b, ret_b;
    volatile LONG signaled;
    DWORD timeout;
    char name[64];
};
static Pair g_p[4];
static int g_n;
static ULONG_PTR sym(const char* name) {
    for (const auto& kv : scaffold::g_names)
        if (kv.second == name) return kv.first;
    return 0;
}
static void arm(ULONG_PTR a, unsigned char* save) {
    DWORD old;
    VirtualProtect((void*)a, 1, PAGE_EXECUTE_READWRITE, &old);
    hostcov::release(a);
    *save = *(unsigned char*)a;
    *(unsigned char*)a = 0xCC;
    FlushInstructionCache(GetCurrentProcess(), (void*)a, 1);
}
static void disarm(ULONG_PTR a, unsigned char b) {
    *(unsigned char*)a = b;
    FlushInstructionCache(GetCurrentProcess(), (void*)a, 1);
}
static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    ULONG_PTR a = (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress;
    for (int k = 0; k < g_n; ++k) {
        Pair& p = g_p[k];
        if (p.sig && a == p.sig) {
            disarm(p.sig, p.sig_b);
            p.sig = 0;
            p.ret = *(ULONG_PTR*)ep->ContextRecord->Rsp;
            arm(p.ret, &p.ret_b);
            fprintf(stderr, "boot: hold: signal function entered (thread %lu, %s)\n", GetCurrentThreadId(), p.name);
        } else if (p.ret && a == p.ret) {
            disarm(p.ret, p.ret_b);
            p.ret = 0;
            InterlockedExchange(&p.signaled, 1);
            fprintf(stderr, "boot: hold: signal function returned (thread %lu, %s)\n", GetCurrentThreadId(), p.name);
        } else if (p.wait && a == p.wait) {
            disarm(p.wait, p.wait_b);
            p.wait = 0;
            DWORD t0 = GetTickCount();
            while (!p.signaled && GetTickCount() - t0 < p.timeout) Sleep(1);
            fprintf(stderr, "boot: hold: thread %lu held %lu ms at the wait function (%s, %s)\n", GetCurrentThreadId(),
                    GetTickCount() - t0, p.signaled ? "signalled" : "TIMED OUT", p.name);
        } else {
            continue;
        }
        ep->ContextRecord->Rip = a;                   // re-execute the restored instruction
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void add(const char* spec) {
    char w[64] = {0}, s[64] = {0};
    unsigned t = 0;
    if (g_n == 4 || sscanf(spec, "%63[^@]@%63[^:;]:%u", w, s, &t) < 2) {
        fprintf(stderr, "boot: hold: bad BOOT_HOLD '%s' (want sub_<wait>@sub_<signal>[:ms], at most 4)\n", spec);
        return;
    }
    ULONG_PTR wa = sym(w), sa = sym(s);
    if (!wa || !sa) {
        fprintf(stderr, "boot: hold: %s or %s not in the map\n", w, s);
        return;
    }
    Pair& p = g_p[g_n];
    p.timeout = t ? t : 10000;
    _snprintf_s(p.name, sizeof(p.name), _TRUNCATE, "%s@%s", w, s);
    p.wait = wa;
    p.sig = sa;
    arm(p.wait, &p.wait_b);
    arm(p.sig, &p.sig_b);
    ++g_n;
    fprintf(stderr, "boot: hold: %s waits for a return from %s (timeout %lu ms)\n", w, s, p.timeout);
}
static void install(const char* spec) {
    AddVectoredExceptionHandler(1, on_exc);
    for (const char* q = spec; q && *q; q = strchr(q, ';') ? strchr(q, ';') + 1 : nullptr) add(q);
    const char* f = getenv("BOOT_HOLD_FRAME");
    if (!(f && *f == '0')) add("sub_140654030@sub_14060e960");
}
}  // namespace hold
// ---- gate aid: BOOT_EXIT_AT=sub_<va>[:N] -- count entries into one function (an int3 at its first byte, re-armed
// after single-stepping the restored instruction) and on the Nth one print "BOOT MILESTONE: sub_<va> entered N
// times" and exit 0. With sub_1409581e0 (MainMenu::AdvanceMovie, called every frame the main menu is up) this is
// "the main menu ran for N frames": the headless boot gate in project-internal tooling ----
namespace exitat {
static ULONG_PTR g_fn;
static unsigned char g_byte;
static volatile LONG g_hits;
static LONG g_want = 1;
static char g_name[64];
static DWORD g_t0;
static DWORD g_rearm_tid;
static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_BREAKPOINT && g_fn && (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress == g_fn) {
        static DWORD t1;
        LONG h = InterlockedIncrement(&g_hits);
        if (h == 1)
            t1 = GetTickCount();
        if (h >= g_want) {
            // first-to-last entry = the frame cost of the menu loop (asm2cpp variants are measured against ours)
            fprintf(stderr, "BOOT MILESTONE: %s entered %ld times (%.1fs after WinMain; %.1f ms per entry after the "
                            "first)\n", g_name, g_want, (GetTickCount() - g_t0) / 1000.0,
                    g_want > 1 ? (GetTickCount() - t1) / (double)(g_want - 1) : 0.0);
            fflush(stderr);
            fflush(stdout);
            lifthits::dump("exit-at");
            TerminateProcess(GetCurrentProcess(), 0);
        }
        *(unsigned char*)g_fn = g_byte;                   // run the real first instruction ...
        FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
        g_rearm_tid = GetCurrentThreadId();
        ep->ContextRecord->Rip = g_fn;
        ep->ContextRecord->EFlags |= 0x100;               // ... then trap once more to re-arm
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_rearm_tid == GetCurrentThreadId() && g_fn) {
        g_rearm_tid = 0;
        *(unsigned char*)g_fn = 0xCC;
        FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void install(const char* spec) {
    long n = 1;
    if (sscanf(spec, "%63[^:]:%ld", g_name, &n) < 1) return;
    g_want = n > 0 ? n : 1;
    g_fn = hold::sym(g_name);
    if (!g_fn) {
        fprintf(stderr, "boot: exit-at: %s not in the map\n", g_name);
        return;
    }
    g_t0 = GetTickCount();
    AddVectoredExceptionHandler(1, on_exc);
    DWORD old;
    VirtualProtect((void*)g_fn, 1, PAGE_EXECUTE_READWRITE, &old);
    hostcov::release(g_fn);
    g_byte = *(unsigned char*)g_fn;
    *(unsigned char*)g_fn = 0xCC;
    FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
    fprintf(stderr, "boot: exit-at: exit 0 on entry #%ld into %s\n", g_want, g_name);
}
}  // namespace exitat
// ---- debugging aid: BOOT_TRACE_CALLS=sub_<va>,sub_<va>,... -- log every entry into the listed functions (thread,
// rcx, rdx, r8) as "TRACE sub_<va> tid=.. rcx=.. rdx=.. r8=..", same int3 + single-step re-arm as exit-at; up to 16
// functions, 4000 lines in all. For object-lifetime races: grep the log for the pointer a crash reports ----
namespace tracecalls {
static ULONG_PTR g_fn[16];
static unsigned char g_byte[16];
static char g_name[16][24];
static int g_n;
static volatile LONG g_lines;
static __declspec(thread) int t_rearm = -1;
static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    ULONG_PTR a = (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress;
    if (code == EXCEPTION_BREAKPOINT) {
        for (int i = 0; i < g_n; ++i) {
            if (a != g_fn[i]) continue;
            if (InterlockedIncrement(&g_lines) <= 4000) {
                CONTEXT* c = ep->ContextRecord;
                unsigned long long vt = 0, d0 = 0;
                MEMORY_BASIC_INFORMATION mi;            // [rcx] (the vtable of a this) and [rdx] when readable
                if (c->Rcx && VirtualQuery((void*)c->Rcx, &mi, sizeof(mi)) && mi.State == MEM_COMMIT &&
                    !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    vt = *(unsigned long long*)c->Rcx;
                if (c->Rdx && VirtualQuery((void*)c->Rdx, &mi, sizeof(mi)) && mi.State == MEM_COMMIT &&
                    !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    d0 = *(unsigned long long*)c->Rdx;
                // from= the return address (at entry [rsp]): the caller, also for virtual calls
                fprintf(stderr, "TRACE %s tid=%lu rcx=%llx [rcx]=%s rdx=%llx [rdx]=%llx r8=%llx from=%s\n", g_name[i],
                        GetCurrentThreadId(), (unsigned long long)c->Rcx, rva((void*)vt).c_str(),
                        (unsigned long long)c->Rdx, d0, (unsigned long long)c->R8, rva(*(void**)c->Rsp).c_str());
            }
            *(unsigned char*)a = g_byte[i];
            FlushInstructionCache(GetCurrentProcess(), (void*)a, 1);
            t_rearm = i;
            ep->ContextRecord->Rip = a;
            ep->ContextRecord->EFlags |= 0x100;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    } else if (code == EXCEPTION_SINGLE_STEP && t_rearm >= 0) {
        int i = t_rearm;
        t_rearm = -1;
        *(unsigned char*)g_fn[i] = 0xCC;
        FlushInstructionCache(GetCurrentProcess(), (void*)g_fn[i], 1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void install(const char* spec) {
    char buf[512];
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    AddVectoredExceptionHandler(1, on_exc);
    for (char* tok = strtok(buf, ","); tok && g_n < 16; tok = strtok(NULL, ",")) {
        ULONG_PTR f = hold::sym(tok);
        if (!f) {
            fprintf(stderr, "boot: trace: %s not in the map\n", tok);
            continue;
        }
        strncpy(g_name[g_n], tok, sizeof(g_name[0]) - 1);
        DWORD old;
        VirtualProtect((void*)f, 1, PAGE_EXECUTE_READWRITE, &old);
        hostcov::release(f);
        g_byte[g_n] = *(unsigned char*)f;
        g_fn[g_n++] = f;
        *(unsigned char*)f = 0xCC;
        FlushInstructionCache(GetCurrentProcess(), (void*)f, 1);
    }
    fprintf(stderr, "boot: trace: %d functions armed\n", g_n);
}
}  // namespace tracecalls
// ---- scaffolding: BOOT_SHOT=<path>@<sec>[,<sec>...] -- PNG screenshots of the presented frame, read from the swap
// chain's back buffer in Present (scaffold/d3dshot.h, the same code as the retail capture proxy's `shot`; unlike
// BOOT_PEEK's GDI copy it works on a private desktop). The seconds count from BOOT_SHOT_AFTER = winmain (default) |
// menu (BOOT_SHOT_MENU_FRAMES entries into BOOT_COC_AT, default 30 -- the BOOT_COC / BOOT_INPUT main-menu counter,
// whose N wins when one of them is set) | coc (BOOT_COC issued, or an input-script `console coc ...`) | ingame (player
// in a cell with 3D loaded and no pausing menu for 2 s). Several times: <stem>_<sec>.png. The input script's
// `shot <name>` writes <folder of the BOOT_SHOT path, else BOOT_SHOT_DIR, else the working directory>\<name>.png at
// the next Present. Lines "boot: shot: ..." (path, size, format, frame, non-black fraction, mean RGB) ----
namespace shot {
enum { AFTER_WINMAIN, AFTER_MENU, AFTER_COC, AFTER_INGAME };
static int g_after = AFTER_WINMAIN;
static bool g_on;
static char g_dir[MAX_PATH];
static void log_line(const char* line) { fprintf(stderr, "boot: %s\n", line); }
static void on_coc() {
    static volatile LONG done;
    if (g_on && g_after == AFTER_COC && !InterlockedExchange(&done, 1)) d3dshot::anchor("coc issued");
}
static void cmd(const char* name) {
    char p[MAX_PATH];
    d3dshot::resolve(name, g_dir, p, sizeof(p));
    d3dshot::request(p);
}
}  // namespace shot
// ---- cell ladder: BOOT_COC=<editorID>[@N] -- the console's "coc <editorID>" (center on cell), issued once the main
// menu has run N frames (default 30; counted at BOOT_COC_AT, default MainMenu::AdvanceMovie sub_1409581e0, with the
// int3 + single-step re-arm of exit-at -- so BOOT_EXIT_AT must name another function). Console::ExecuteCommand
// (sub_140909e00) only queues a task that the main thread runs, so a helper thread calls it with a stand-in for the
// console movie's argument object (+0x28 -> a value whose +0x10 is the command text; flag bit 6 at +8 clear = inline
// string). This is the same path a typed "coc" takes in retail ----
namespace coc {
static ULONG_PTR g_fn;
static unsigned char g_byte;
static volatile LONG g_hits;
static LONG g_want = 30;
static char g_cmd[160];
static HANDLE g_ev;
static DWORD g_rearm_tid;
static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_BREAKPOINT && g_fn && (ULONG_PTR)ep->ExceptionRecord->ExceptionAddress == g_fn) {
        LONG h = InterlockedIncrement(&g_hits);
        *(unsigned char*)g_fn = g_byte;
        FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
        ep->ContextRecord->Rip = g_fn;
        if (h >= g_want) {
            SetEvent(g_ev);                               // done counting: the hook stays disarmed
        } else {
            g_rearm_tid = GetCurrentThreadId();
            ep->ContextRecord->EFlags |= 0x100;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_rearm_tid == GetCurrentThreadId() && g_fn) {
        g_rearm_tid = 0;
        *(unsigned char*)g_fn = 0xCC;
        FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static DWORD WINAPI issue(void*) {
    WaitForSingleObject(g_ev, INFINITE);
    ULONG_PTR exec = hold::sym("sub_140909e00");
    if (!exec) {
        fprintf(stderr, "boot: coc: Console::ExecuteCommand (sub_140909e00) not in the map\n");
        return 0;
    }
    static struct { char pad0[8]; unsigned flags; unsigned pad0c; const char* text; char pad18[0x28]; } val = {};
    static char args[0x40];
    val.text = g_cmd;
    *(void**)(args + 0x28) = &val;
    fprintf(stderr, "BOOT MILESTONE: coc issued (\"%s\") after %ld main-menu frames\n", g_cmd, g_want);
    fflush(stderr);
    ((long long (*)(char*))exec)(args);
    shot::on_coc();   // BOOT_SHOT_AFTER=coc counts from here
    return 0;
}
// the main-menu frame counter alone: g_ev is set on entry #n into BOOT_COC_AT (shared with BOOT_INPUT)
static bool arm_counter(long n) {
    if (g_ev) return true;                                // already counting (BOOT_COC and BOOT_INPUT together)
    g_want = n > 0 ? n : 1;
    const char* at = getenv("BOOT_COC_AT");
    g_fn = hold::sym(at ? at : "sub_1409581e0");
    if (!g_fn) {
        fprintf(stderr, "boot: coc: %s not in the map\n", at ? at : "sub_1409581e0");
        return false;
    }
    g_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    AddVectoredExceptionHandler(1, on_exc);
    DWORD old;
    VirtualProtect((void*)g_fn, 1, PAGE_EXECUTE_READWRITE, &old);
    hostcov::release(g_fn);
    g_byte = *(unsigned char*)g_fn;
    *(unsigned char*)g_fn = 0xCC;
    FlushInstructionCache(GetCurrentProcess(), (void*)g_fn, 1);
    return true;
}
static void install(const char* spec) {
    char cell[128] = {};
    long n = 30;
    if (sscanf(spec, "%127[^@]@%ld", cell, &n) < 1) return;
    // a value with a space is a whole console command (e.g. "cow Tamriel 4 -12": exterior by grid, no name lookup)
    snprintf(g_cmd, sizeof(g_cmd), strchr(cell, ' ') ? "%s" : "coc %s", cell);
    if (!arm_counter(n)) return;
    CreateThread(NULL, 0, issue, NULL, 0, NULL);
    const char* at = getenv("BOOT_COC_AT");
    fprintf(stderr, "boot: coc: \"%s\" after %ld entries into %s\n", g_cmd, g_want, at ? at : "sub_1409581e0");
}
}  // namespace coc
// ---- test input: BOOT_INPUT=<script>[@N] -- scripted keyboard / mouse / gamepad input and console commands
// (scaffold/inputscript.h, the same injector and script format as the retail capture proxy's input_script). The
// timeline starts after N main-menu frames (default 30, counted like BOOT_COC; with BOOT_COC set too, its N wins)
// AND once the process is quiet (BOOT_INPUT_SETTLE, see settle() below). Lines are logged to stderr as "boot: input: ..." ----
namespace input {
extern "C" char DAT_143230778[];                      // PlayerCharacter singleton (NiPointer)
static void log_line(const char* line) { fprintf(stderr, "boot: %s\n", line); }
static void* player() { return *(void**)g_pPlayer; }
extern "C" char DAT_14219e5c0[];                      // UI singleton (wait_ingame reads numPausesGame)
static void* ui() { return *(void**)UI_pInstance; }
// `dump3d`: TESForm::LookupByID (sub_1401e5860) and the RTTI class of an object (introspect.h)
static void* form_by_id(unsigned id) {
    ULONG_PTR f = hold::sym("sub_1401e5860");
    return f ? ((void* (*)(unsigned))f)(id) : nullptr;
}
// `peekf`: our address of the function at a retail VA (the map's sub_<va> name)
static void* func_by_va(unsigned long long va) {
    char name[32];
    sprintf_s(name, "sub_%llx", va);
    return (void*)hold::sym(name);
}
// `peekf @<va>`: our address of the retail global (the map's DAT_<va> name)
static void* data_by_va(unsigned long long va) {
    char name[32];
    sprintf_s(name, "DAT_%llx", va);
    for (const auto& kv : scaffold::all_syms())
        if (kv.second == name) return (void*)kv.first;
    return nullptr;
}
// `stacks`: every other thread of the process, suspended one at a time, its stack printed (print_stack, crash reporter)
static void all_stacks() {
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            CONTEXT c = {};
            c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(h, &c)) {
                fprintf(stderr, "boot: stacks: thread %lu rip %s\n", te.th32ThreadID, rva((void*)c.Rip).c_str());
                print_stack(c, 16);
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    fflush(stderr);
}
static const char* class_name(void* obj) {
    static char buf[128];   // dump3d runs on the input thread only
    std::string c = introspect::class_of(obj, [](const void* p) { return scaffold::near_sym(p); });
    strncpy_s(buf, c.c_str(), _TRUNCATE);
    return buf;
}
static void console(const char* text) {
    ULONG_PTR exec = hold::sym("sub_140909e00");          // Console::ExecuteCommand: queues a main-thread task
    if (!exec) {
        fprintf(stderr, "boot: input: Console::ExecuteCommand (sub_140909e00) not in the map\n");
        return;
    }
    struct Val { char pad0[8]; unsigned flags; unsigned pad0c; const char* text; char pad18[0x28]; };
    static char cmds[16][200];
    static Val vals[16];
    static char args[16][0x40];
    static volatile LONG next;
    int i = (int)(InterlockedIncrement(&next) & 15);
    strncpy(cmds[i], text, sizeof(cmds[i]) - 1);
    cmds[i][sizeof(cmds[i]) - 1] = 0;
    vals[i] = Val{};
    vals[i].text = cmds[i];
    memset(args[i], 0, sizeof(args[i]));
    *(void**)(args[i] + 0x28) = &vals[i];
    ((long long (*)(char*))exec)(args[i]);
    if (!_strnicmp(text, "coc ", 4)) shot::on_coc();
}
// `console` on the main thread (inputscript::main_poll): run the console script queue now (sub_1409928f0 over
// sub_140992740, what the frame's job sub_1406e4e80 does) = Script::CompileAndRun of each queued command
static void console_flush() {
    static ULONG_PTR q = hold::sym("sub_140992740"), run = hold::sym("sub_1409928f0");
    if (q && run) ((void (*)(void*))run)(((void* (*)())q)());
}
typedef BOOL(WINAPI* PeekMessageA_t)(LPMSG, HWND, UINT, UINT, UINT);
static BOOL WINAPI peek_message_a(LPMSG m, HWND w, UINT lo, UINT hi, UINT rm) {   // the game's message loop
    static PeekMessageA_t real = (PeekMessageA_t)GetProcAddress(GetModuleHandleA("user32.dll"), "PeekMessageA");
    if (GetCurrentThreadId() == g_game_tid) inputscript::main_poll();
    return real(m, w, lo, hi, rm);
}
static void exit_process(int code) {
    if (hostcov::g_sites && hostcov::g_out) hostcov::dump();
    lifthits::dump("exit");
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
}
// Settle (misc4, 2026-11-22): after the N main-menu frames, also wait until the PROCESS is quiet -- CPU time of all
// its threads over the last second below <cores> (default 2.0), at most <max ms> (default 60000);
// BOOT_INPUT_SETTLE=<max ms>[,<cores>], 0 = off. Why: a fresh test profile starts with a cold NVIDIA shader cache (one
// DXCache file per exe), and the driver then compiles on every logical CPU (~14 cores for 10-20 s) after the menu
// appears; a timeline (its first `coc`) started at frame 30 loads on a saturated CPU (coc 5.7-6.3 s instead of
// 3.5-4.4 s) and the post-load Papyrus work lands 2-3 s later relative to wait_ingame. The retail proxy starts only
// when the menu is quiet (AdvanceMovie + 4 s without a new function) and its profiles keep a warm cache. A quiet
// main menu uses ~1.05 cores.
static void settle() {
    long max_ms = 60000;
    double cores = 2.0;
    if (const char* s = getenv("BOOT_INPUT_SETTLE")) {
        max_ms = atol(s);
        if (const char* c = strchr(s, ',')) cores = atof(c + 1);
    }
    if (max_ms <= 0) return;
    auto cpu = []() -> ULONGLONG {   // process kernel + user time, 100 ns units
        FILETIME c, e, k, u;
        if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
        return (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
    };
    const int W = 4;   // 4 samples x 250 ms = the 1 s window
    ULONGLONG cs[W + 1];
    DWORD ts[W + 1];
    DWORD t0 = GetTickCount();
    double used = 0;
    int n = 0;
    for (;;) {
        for (int i = W; i > 0; --i) cs[i] = cs[i - 1], ts[i] = ts[i - 1];
        cs[0] = cpu();
        ts[0] = GetTickCount();
        if (++n > W && ts[0] != ts[W]) {
            used = (double)(cs[0] - cs[W]) / (10000.0 * (double)(ts[0] - ts[W]));
            if (used < cores) break;
        }
        if (ts[0] - t0 >= (DWORD)max_ms) {
            fprintf(stderr, "boot: input: main menu NOT quiet after %lu ms (process CPU %.2f cores >= %.2f): starting anyway\n",
                    ts[0] - t0, used, cores);
            return;
        }
        Sleep(250);
    }
    fprintf(stderr, "boot: input: main menu quiet after %lu ms (process CPU %.2f cores over 1 s, < %.2f)\n",
            GetTickCount() - t0, used, cores);
}
static DWORD WINAPI starter(void*) {
    WaitForSingleObject(coc::g_ev, INFINITE);
    settle();
    fprintf(stderr, "BOOT MILESTONE: input timeline started after %ld main-menu frames\n", coc::g_want);
    inputscript::start();
    return 0;
}
static void install(const char* spec) {
    char path[MAX_PATH] = {};
    long n = 30;
    const char* at = strrchr(spec, '@');
    if (at && at[1] >= '0' && at[1] <= '9') {
        n = atol(at + 1);
        memcpy(path, spec, (size_t)(at - spec) < sizeof(path) - 1 ? (size_t)(at - spec) : sizeof(path) - 1);
    } else {
        strncpy(path, spec, sizeof(path) - 1);
    }
    inputscript::Env env = {log_line, player, console, exit_process, ui, shot::cmd, form_by_id, class_name, all_stacks,
                            console_flush, func_by_va, data_by_va};
    if (!inputscript::install(path, env)) return;
    if (!scaffold::redirect("user32.dll", "PeekMessageA", (void*)peek_message_a))
        fprintf(stderr, "boot: input: PeekMessageA not imported: console commands keep the game's own queue\n");
    if (!coc::arm_counter(n)) return;
    CreateThread(NULL, 0, starter, NULL, 0, NULL);
}
}  // namespace input
// BOOT_SHOT (see namespace shot above): call after d3dtrace::install (when the tracer owns Present the shots ride on
// its hook) and after BOOT_COC / BOOT_INPUT (they share the main-menu counter)
namespace shot {
static DWORD WINAPI menu_waiter(void*) {
    WaitForSingleObject(coc::g_ev, INFINITE);
    char why[96];
    snprintf(why, sizeof(why), "main menu (%ld entries into the BOOT_COC_AT function)", coc::g_want);
    d3dshot::anchor(why);
    return 0;
}
static void install(const char* spec) {   // spec may be null: only the input script's `shot` commands
    d3dshot::set_log(log_line);
    char path[MAX_PATH] = {};
    const char* times = "10";
    if (spec) {
        const char* at = strrchr(spec, '@');
        size_t n = at ? (size_t)(at - spec) : strlen(spec);
        memcpy(path, spec, n < sizeof(path) - 1 ? n : sizeof(path) - 1);
        if (at) times = at + 1;
    }
    char cwd[MAX_PATH] = ".";
    GetCurrentDirectoryA(sizeof(cwd), cwd);
    if (path[0]) {
        char full[MAX_PATH];
        d3dshot::resolve(path, cwd, full, sizeof(full));
        strncpy(path, full, sizeof(path) - 1);
        strncpy(g_dir, path, sizeof(g_dir) - 1);
        if (char* sl = strrchr(g_dir, '\\')) *sl = 0;
    } else if (const char* d = getenv("BOOT_SHOT_DIR")) {
        bool abs = (d[0] && d[1] == ':') || d[0] == '\\' || d[0] == '/';
        snprintf(g_dir, sizeof(g_dir), abs ? "%s" : "%s\\%s", abs ? d : cwd, d);
    } else {
        strncpy(g_dir, cwd, sizeof(g_dir) - 1);
    }
    if (const char* a = getenv("BOOT_SHOT_AFTER")) {
        if (!_stricmp(a, "menu")) g_after = AFTER_MENU;
        else if (!_stricmp(a, "coc")) g_after = AFTER_COC;
        else if (!_stricmp(a, "ingame")) g_after = AFTER_INGAME;
    }
    if (!d3dshot::hook_present()) return;
    g_on = true;
    if (!path[0]) {
        fprintf(stderr, "boot: shot: only the input script's `shot` commands (folder %s)\n", g_dir);
        return;
    }
    int n = d3dshot::add_timed(path, times);
    static const char* const names[] = {"WinMain", "the main menu", "the coc", "in game"};
    fprintf(stderr, "boot: shot: %d shot(s) %s at +[%s] s after %s\n", n, path, times, names[g_after]);
    if (g_after == AFTER_WINMAIN) {
        d3dshot::anchor("WinMain");
    } else if (g_after == AFTER_INGAME) {
        d3dshot::start_ingame_watch(input::player, input::ui);
    } else if (g_after == AFTER_MENU) {
        const char* nf = getenv("BOOT_SHOT_MENU_FRAMES");
        if (coc::arm_counter(nf ? atol(nf) : 30)) CreateThread(NULL, 0, menu_waiter, NULL, 0, NULL);
    }
}
}  // namespace shot
// ---- gate aid: BOOT_MUTE=1 -- silence the game without skipping its audio path (scaffold/mute.h, shared with the
// retail capture proxy) ----
static bool mute_redirect(const char* dll, const char* fn, void* hook) { return scaffold::redirect(dll, fn, hook); }
static void* d3d_patch(void* hook) {   // d3ddebug: swap the exe's D3D11CreateDeviceAndSwapChain import
    void** s = scaffold::iat_slot("d3d11.dll", "D3D11CreateDeviceAndSwapChain");
    if (!s) return nullptr;
    void* prev = *s;
    scaffold::redirect("d3d11.dll", "D3D11CreateDeviceAndSwapChain", hook);
    return prev;
}
static void* x3d_patch(void* hook) {   // xa2trace: take over X3DAudio1_7!X3DAudioCalculate
    // a DELAY-loaded import: its slot is the map's data symbol __imp_X3DAudioCalculate (holding the load thunk until the
    // first call). Resolve the real function ourselves and put the hook in the slot -- the delay loader then never runs.
    void* real = (void*)GetProcAddress(LoadLibraryA("X3DAudio1_7.dll"), "X3DAudioCalculate");
    if (!real) return nullptr;
    for (const auto& s : scaffold::all_syms())
        if (s.second == "__imp_X3DAudioCalculate") {
            DWORD old;
            VirtualProtect((void*)s.first, sizeof(void*), PAGE_READWRITE, &old);
            *(void**)s.first = hook;
            VirtualProtect((void*)s.first, sizeof(void*), old, &old);
            return real;
        }
    return nullptr;
}
static void* xa2_patch(void* hook) {   // xa2trace: swap the exe's CoCreateInstance import, return the previous target
    void** s = scaffold::iat_slot("ole32.dll", "CoCreateInstance");
    if (!s) return nullptr;
    void* prev = *s;
    scaffold::redirect("ole32.dll", "CoCreateInstance", hook);
    return prev;
}
static void mute_log(const char* msg) { fprintf(stderr, "boot: %s\n", msg); }
// ---- debugging aid: BOOT_GUARD=<preferred va>:<len> -- write-protect the page holding [va, va+len) of OUR image and
// log every write into that range (any thread) with the writer's rva and stack; other writes to the page pass
// silently. Each faulting write is let through by unprotecting the page and single-stepping that one instruction ----
namespace guard {
static ULONG_PTR g_lo, g_hi, g_page;
static ULONG_PTR g_slack = 64;      // BOOT_GUARD_SLACK=<n>: count writes starting up to n bytes below the range
static volatile LONG g_hits;
static LONG CALLBACK on_exc(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 &&
        ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        ULONG_PTR a = ep->ExceptionRecord->ExceptionInformation[1];
        if (a < g_page || a >= g_page + 0x1000) return EXCEPTION_CONTINUE_SEARCH;
        // a store reports its FIRST byte: a wide store (memset's 16/32/64-byte stores) that starts below g_lo still
        // overwrites the range -- count any write starting within 64 bytes below it (2026-10-26: a 0xd14-byte
        // memset over the cookie was missed by an `a >= g_lo` test)
        if (a + g_slack > g_lo && a < g_hi && InterlockedIncrement(&g_hits) <= 30) {
            fprintf(stderr, "boot: guard: write at %+lld from the range by %s (thread %lu)\n", (long long)(a - g_lo),
                    rva(ep->ExceptionRecord->ExceptionAddress).c_str(), GetCurrentThreadId());
            print_stack(*ep->ContextRecord, 8);
            fflush(stderr);
        }
        DWORD old;
        VirtualProtect((void*)g_page, 0x1000, PAGE_READWRITE, &old);
        ep->ContextRecord->EFlags |= 0x100;                       // trap after this one instruction
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_page && !(ep->ContextRecord->Dr6 & 0xF)) {
        DWORD old;
        VirtualProtect((void*)g_page, 0x1000, PAGE_READONLY, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void install(const char* spec) {
    unsigned long long va = 0, len = 8;
    if (sscanf(spec, "%llx:%llx", &va, &len) < 1) return;
    char* base = (char*)GetModuleHandleA(NULL);
    g_lo = (ULONG_PTR)(base + (va - 0x140000000ull));
    g_hi = g_lo + len;
    g_page = g_lo & ~(ULONG_PTR)0xFFF;
    if (const char* sl = getenv("BOOT_GUARD_SLACK")) g_slack = (ULONG_PTR)strtoull(sl, nullptr, 0) + 1;
    AddVectoredExceptionHandler(1, on_exc);
    DWORD old;
    VirtualProtect((void*)g_page, 0x1000, PAGE_READONLY, &old);
    fprintf(stderr, "boot: guard: watching %llx..+0x%llx (page write-protected)\n", va, len);
}
}  // namespace guard
// ---- scaffolding: BOOT_PEEK=<sec> [BOOT_PEEK_ALL=1: every thread's stack too] -- after <sec> seconds save the game window's contents to boot_peek.bmp (in the
// working directory) and sample the main thread's instruction pointer 5 times (is it looping, waiting, stuck?). The
// GDI copy reads black on a private desktop and for a DXGI swap chain: for the frame itself use BOOT_SHOT ----
static void save_window_bmp(HWND h, const char* path) {
    RECT r;
    if (!GetClientRect(h, &r) || r.right <= 0 || r.bottom <= 0) { fprintf(stderr, "boot: peek: no client rect\n"); return; }
    int w = r.right, hgt = r.bottom;
    HDC wdc = GetDC(h), mdc = CreateCompatibleDC(wdc);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = hgt; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = NULL;
    HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = SelectObject(mdc, bmp);
    // BitBlt, not PrintWindow: PrintWindow sends WM_PRINT to the window's thread and hangs when that thread is the
    // stuck main thread we are peeking at
    BOOL ok = BitBlt(mdc, 0, 0, w, hgt, wdc, 0, 0, SRCCOPY);
    GdiFlush();
    unsigned long long sum = 0, nonblack = 0;
    for (int i = 0; i < w * hgt; ++i) { unsigned p = ((unsigned*)bits)[i] & 0xffffff; sum += p != 0; nonblack += p != 0; }
    FILE* f = fopen(path, "wb");
    if (f) {
        BITMAPFILEHEADER fh = {};
        fh.bfType = 0x4d42; fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
        fh.bfSize = fh.bfOffBits + w * hgt * 4;
        fwrite(&fh, sizeof fh, 1, f); fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f); fwrite(bits, 4, (size_t)w * hgt, f);
        fclose(f);
    }
    fprintf(stderr, "boot: peek: %dx%d visible=%d BitBlt=%d non-black pixels %llu -> %s\n", w, hgt,
            IsWindowVisible(h), ok, nonblack, path);
    SelectObject(mdc, old); DeleteObject(bmp); DeleteDC(mdc); ReleaseDC(h, wdc);
}
static DWORD WINAPI peek_thread(void* p) {
    Sleep((DWORD)(size_t)p * 1000);
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_main_tid);
    for (int i = 0; i < 5 && th; ++i) {
        CONTEXT c = {}; c.ContextFlags = CONTEXT_FULL;
        SuspendThread(th);
        if (GetThreadContext(th, &c)) {
            fprintf(stderr, "boot: peek: main thread at %s\n", rva((void*)c.Rip).c_str());
            if (i == 0) {
                print_stack(c, 16);                    // walk the stack once
                // the registers and what rcx/rbx point to: a thread spinning on a lock has the lock there
                // (BSReadWriteLock: owner thread id, then the count)
                fprintf(stderr, "boot: peek:   rcx=%llx rbx=%llx rdi=%llx rsi=%llx\n", c.Rcx, c.Rbx, c.Rdi, c.Rsi);
                const unsigned long long regs[4] = {c.Rcx, c.Rbx, c.Rdi, c.Rsi};
                static const char* const names[4] = {"rcx", "rbx", "rdi", "rsi"};
                for (int k = 0; k < 4; ++k) {
                    MEMORY_BASIC_INFORMATION mi;
                    if (regs[k] && VirtualQuery((void*)regs[k], &mi, sizeof mi) && mi.State == MEM_COMMIT &&
                        !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                        fprintf(stderr, "boot: peek:   [%s] = %08x %08x\n", names[k],
                                ((unsigned*)regs[k])[0], ((unsigned*)regs[k])[1]);
                }
                fprintf(stderr, "boot: peek:   main thread id %lu\n", g_main_tid);
            }
        }
        ResumeThread(th);
        Sleep(200);
    }
    // BOOT_PEEK_ALL=1: also walk every other thread once -- a main thread blocked in a wait (Present, an event) is
    // waiting on SOMEONE: the thread holding the lock / never signalling shows up here
    if (getenv("BOOT_PEEK_ALL")) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te = {}; te.dwSize = sizeof te;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId() ||
                te.th32ThreadID == g_main_tid)
                continue;
            HANDLE t2 = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
            if (!t2) continue;
            CONTEXT c = {}; c.ContextFlags = CONTEXT_FULL;
            SuspendThread(t2);
            if (GetThreadContext(t2, &c)) {
                fprintf(stderr, "boot: peek: thread %lu at %s\n", te.th32ThreadID, rva((void*)c.Rip).c_str());
                print_stack(c, 12);
            }
            ResumeThread(t2);
            CloseHandle(t2);
        }
        CloseHandle(snap);
    }
    if (g_hwnd) save_window_bmp(g_hwnd, "boot_peek.bmp");
    else fprintf(stderr, "boot: peek: no game window recorded\n");
    fflush(stderr);
    return 0;
}
static void flush_cov() {   // keep the coverage of a run that stops
    if (hostcov::g_sites && hostcov::g_out) hostcov::dump();
    lifthits::dump("stop");
}   // keep the coverage of a run that stops

// ---- scaffolding: BOOT_TRACE_ALLOC=<n> logs the first n allocations of the Scaleform global heap (vtable 0x141a9c510,
// Alloc = slot 0x50, sub_14117c1c0): size and returned pointer -- is a bad pointer coming out of the allocator? ----
extern "C" char vtbl_141a9c510[];
typedef void* (*SfAlloc_t)(void*, unsigned long long, unsigned long long, unsigned long long);
static SfAlloc_t g_sf_alloc;
static volatile long g_sf_left;
static void* sf_alloc_trace(void* heap, unsigned long long size, unsigned long long a3, unsigned long long a4) {
    void* p = g_sf_alloc(heap, size, a3, a4);
    if (InterlockedDecrement(&g_sf_left) >= 0)
        fprintf(stderr, "boot: sf-alloc heap=%p size=0x%llx -> %p (from %s)\n", heap, size, p,
                rva(_ReturnAddress()).c_str());
    return p;
}
static void hook_sf_alloc(int n) {
    void** slot = (void**)(vtbl_141a9c510 + 0x50);
    DWORD old;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return;
    g_sf_alloc = (SfAlloc_t)*slot;
    g_sf_left = n;
    *slot = (void*)sf_alloc_trace;
    VirtualProtect(slot, 8, old, &old);
}

// what _get_narrow_winmain_command_line returns: the command line after the program name and its blanks
static char* winmain_cmdline() {
    char* p = GetCommandLineA();
    bool quoted = false;
    while (*p > ' ' || (*p && quoted)) { if (*p == '"') quoted = !quoted; ++p; }
    while (*p && *p <= ' ') ++p;
    return p;
}
}  // namespace boot

int main() {
    using namespace boot;
    hostlog::to_file_if_unread();   // first: the crash report must have somewhere to go
    // Not in the original: tell Windows that the program knows about screen scaling. On a scaled screen (150 %, 200 %)
    // Windows enlarges the window of a program that does not, and a borderless game shows only its upper left part.
    SetProcessDPIAware();
    setvbuf(stderr, NULL, _IONBF, 0);
    scaffold::g_tag = "boot";
    scaffold::g_before_stub_exit = flush_cov;
    scaffold::load_stub_set();
    scaffold::patch_stub_hit();
    fprintf(stderr, "boot: %zu trapping stubs known from the map\n", scaffold::g_stubs.size());
    if (!scaffold::redirect("user32.dll", "CreateWindowExA", (void*)create_window_ex_a))
        fprintf(stderr, "boot: note: CreateWindowExA not imported by this image (window creation not linked yet)\n");
    if (auto real_suef = (LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(LPTOP_LEVEL_EXCEPTION_FILTER))GetProcAddress(
            GetModuleHandleA("kernel32.dll"), "SetUnhandledExceptionFilter"))
        real_suef(host_unhandled);   // before the redirect below (which only records the game's own filter)
    if (const char* tc = getenv("BOOT_TEST_CRASH"))
        if (HANDLE t = CreateThread(nullptr, 0, test_crash_thread, (void*)(ULONG_PTR)strtoul(tc, nullptr, 10), 0, nullptr))
            CloseHandle(t);
    scaffold::redirect("kernel32.dll", "SetUnhandledExceptionFilter", (void*)set_uef);
    if (getenv("BOOT_TRACE_FILES")) scaffold::redirect("kernel32.dll", "CreateFileA", (void*)trace_create_file_a);
    _set_invalid_parameter_handler(on_invalid_parameter);
    signal(SIGABRT, on_sigabrt);
    std::set_terminate(on_terminate);
    // the game's third-party DLLs (bink2w64, steam_api64, XINPUT1_3, X3DAudio1_7, d3dx9_42) are not linked at build
    // time: bind their imports now, before any static initialiser, as the retail loader would
    resolve_unlinked_imports();
    if (const char* g = getenv("BOOT_GUARD")) guard::install(g);   // before the static initialisers
    if (const char* gh = getenv("BOOT_GUARDHEAP")) {               // before the static initialisers: every game allocation
        if (scaffold::g_names.empty()) scaffold::load_stub_set();
        guardheap::install(gh, scaffold::g_names);
    } else if (const char* hl = getenv("BOOT_HEAPLOG")) {          // only logs, the allocator stays (scaffold/heaplog.h)
        if (scaffold::g_names.empty()) scaffold::load_stub_set();
        heaplog::install(hl, scaffold::g_names);
    }
    if (!scaffold::run_retail_initializers()) return 1;
    if (getenv("BOOT_VEH")) AddVectoredExceptionHandler(1, first_chance);
    if (guardheap::g_reads) {   // after first_chance, so it runs before it: benign stale reads go on, writes still report
        guardheap::g_name = [](void* p) { return scaffold::rva(p); };
        AddVectoredExceptionHandler(1, guardheap::stale_read_veh);
    }
    if (const char* h = getenv("BOOT_HOLD")) hold::install(h);   // after first_chance: called before it
    if (const char* x = getenv("BOOT_EXIT_AT")) exitat::install(x);
    if (getenv("BOOT_MUTE")) mute::install(mute_redirect, mute_log);
    if (const char* xa = getenv("BOOT_XA2TRACE")) xa2trace::install(xa, xa2_patch, x3d_patch, getenv("BOOT_XA2DEBUG") != nullptr);   // BOOT_XA2DEBUG=1: the debug engine   // after BOOT_MUTE: wraps its hook
    if (const char* cc = getenv("BOOT_COC")) coc::install(cc);
    if (const char* in = getenv("BOOT_INPUT")) input::install(in);   // after BOOT_COC: shares its frame counter
    if (const char* tc = getenv("BOOT_TRACE_CALLS")) tracecalls::install(tc);
    if (const char* ct = getenv("BOOT_CALLTRACE")) calltrace::install(ct, scaffold::g_names);
    if (const char* hc = getenv("BOOT_HANDLECHECK")) {
        auto nsym = [](const void* p) { return scaffold::near_sym(p); };
        handlecheck::install(hc, nsym);
    }
    if (const char* ta = getenv("BOOT_TRACE_ALLOC")) hook_sf_alloc(atoi(ta) > 0 ? atoi(ta) : 40);
    g_main_tid = GetCurrentThreadId();
    if (const char* dt = getenv("BOOT_D3DTRACE")) d3dtrace::install(dt, getenv("BOOT_D3DFRAME"));
    if (getenv("BOOT_D3DDEBUG")) d3ddebug::install(d3d_patch);   // after d3dtrace: wraps its hook
    if (getenv("BOOT_SHOT") || inputscript::uses_shot()) shot::install(getenv("BOOT_SHOT"));   // after d3dtrace
    if (const char* pk = getenv("BOOT_PEEK")) CreateThread(NULL, 0, peek_thread, (void*)(size_t)atoi(pk), 0, NULL);
    STARTUPINFOW si;
    GetStartupInfoW(&si);
    int show = (si.dwFlags & STARTF_USESHOWWINDOW) ? si.wShowWindow : SW_SHOWDEFAULT;
    fprintf(stderr, "boot: WinMain(cmdline=\"%s\")\n", winmain_cmdline());
    hostsnap::write(1, "WinMain entry", "cp1_winmain.snap", nullptr);
    hostcov::mark_winmain();   // coverage timeline relative to WinMain entry, like the retail capture
    long long rc = sub_140651300(GetModuleHandleA(NULL), NULL, winmain_cmdline(), show);
    fprintf(stderr, "boot: WinMain returned %lld\n", rc);
    return (int)rc;
}
