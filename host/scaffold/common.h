// scaffold/common.h -- small helpers every runnable host needs (measurement/printing scaffolding, NOT game code).
//   * install_crash_reporter(): unhandled-exception filter printing the code, the faulting rva and an unwound stack
//     ("#nn rva 0x..." per frame, pipe through project-internal tooling); coverage.h installs its own richer one when
//     HOST_COVERAGE is set, so this one is only the fallback;
//   * F<T>(p, off): unaligned field read; fnv64(); esc(): the oracles' byte escaping (0x20..0x7e verbatim except
//     '\' -> "\\\\", everything else \xHH); py_repr(): Python's repr() of a double (the oracles print floats that way);
//   * host_map_path(): the link map of this exe (HOST_COVERAGE_MAP, else HOST_MAP, else <exe dir>\..\build\<stem>.map).
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <string>

namespace scaffold {

static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
    char* base = (char*)GetModuleHandleA(NULL);
    fprintf(stderr, "CRASH code=0x%08lx at rva 0x%llx\n", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)((char*)ep->ExceptionRecord->ExceptionAddress - base));
    if (ep->ExceptionRecord->NumberParameters >= 2)
        fprintf(stderr, "  access %s address 0x%llx\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    CONTEXT ctx = *ep->ContextRecord;
    fprintf(stderr, "  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx rsp=%llx\n", ctx.Rax,
            ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi, ctx.R8, ctx.R9, ctx.Rsp);
    if (ctx.Rip < (DWORD64)base || ctx.Rip > (DWORD64)base + 0x10000000) {   // call through a bad pointer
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
static void install_crash_reporter() {
    if (!getenv("HOST_COVERAGE")) SetUnhandledExceptionFilter(crash_filter);   // coverage.h has its own
}

template <class T> static T F(const void* p, size_t off) { T v; memcpy(&v, (const char*)p + off, sizeof v); return v; }

// basis: strings_oracle/bsa_oracle use 1469598103934665603 (the FNV offset basis with its last digit dropped);
// nif_oracle uses the standard 0xcbf29ce484222325 -- each host passes what its oracle uses
static unsigned long long fnv64(const void* p, size_t n, unsigned long long basis = 1469598103934665603ull) {
    unsigned long long h = basis;
    for (size_t i = 0; i < n; ++i) { h ^= ((const unsigned char*)p)[i]; h *= 1099511628211ull; }
    return h;
}

static std::string esc(const void* p, size_t n) {
    std::string o;
    char b[8];
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = ((const unsigned char*)p)[i];
        if (c == 0x5c) o += "\\\\";
        else if (c >= 0x20 && c < 0x7f) o += (char)c;
        else { snprintf(b, sizeof b, "\\x%02x", c); o += b; }
    }
    return o;
}

// Python repr(float): the shortest digit string that round-trips the double; fixed notation when the decimal
// exponent is in [-4, 16), else d.ddde+XX (two exponent digits at least); integral fixed values get ".0".
static std::string py_repr(double v) {
    if (v != v) return "nan";
    if (v == HUGE_VAL) return "inf";
    if (v == -HUGE_VAL) return "-inf";
    char b[64];
    int p = 1;
    for (; p <= 17; ++p) {
        snprintf(b, sizeof b, "%.*e", p - 1, v);
        if (strtod(b, NULL) == v) break;
    }
    // b = [-]d.ddde[+-]XX : split digits and exponent
    std::string s(b), sign;
    if (s[0] == '-') { sign = "-"; s = s.substr(1); }
    size_t e = s.find('e');
    int ex = atoi(s.c_str() + e + 1);
    std::string dig;
    for (size_t i = 0; i < e; ++i) if (s[i] != '.') dig += s[i];
    while (dig.size() > 1 && dig.back() == '0') dig.pop_back();
    if (v == 0) return sign + "0.0";
    int decpt = ex + 1;                                   // digits d1d2... * 10^(decpt - ndigits)
    std::string out;
    if (decpt > -4 && decpt <= 16) {
        if (decpt <= 0) out = "0." + std::string(-decpt, '0') + dig;
        else if ((size_t)decpt >= dig.size()) out = dig + std::string(decpt - dig.size(), '0') + ".0";
        else out = dig.substr(0, decpt) + "." + dig.substr(decpt);
    } else {
        out = dig.substr(0, 1);
        if (dig.size() > 1) out += "." + dig.substr(1);
        snprintf(b, sizeof b, "e%c%02d", ex < 0 ? '-' : '+', ex < 0 ? -ex : ex);
        out += b;
    }
    return sign + out;
}

static std::string host_map_path() {
    if (const char* m = getenv("HOST_COVERAGE_MAP")) return m;
    if (const char* m = getenv("HOST_MAP")) return m;
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string p(exe);
    size_t s = p.find_last_of("\\/");
    std::string dir = p.substr(0, s), stem = p.substr(s + 1);
    if (stem.size() > 4) stem = stem.substr(0, stem.size() - 4);
    return dir + "\\..\\build\\" + stem + ".map";
}

}  // namespace scaffold
