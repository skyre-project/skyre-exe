// heaplog.h -- BOOT_HEAPLOG=<entries>[,<frames>]: record the last allocations and frees of the GAME allocator and print, on a
// crash, the history of the blocks behind the registers (OUR scaffolding, GPL-3.0-or-later; not retail behaviour).
// Unlike BOOT_GUARDHEAP this only LOGS: the game's own allocator goes on unchanged, so a play build can run with it. It is for
// crashes that happen too rarely to reproduce under the guard: a live object whose first field was overwritten, e.g. by a
// second free of its block through an old pointer, or by a write past the end of the block below it.
//
// How: the first instructions of three functions of ours are moved into a stub and replaced by a jump to a hook, which calls
// the moved instructions + the rest of the function and writes one 32-byte record into a fixed ring:
//   sub_140cde250  MemoryManager::Allocate(mm, size, align, aligned)          logged after it returned
//   sub_140cde6a0  MemoryManager::Free(mm, p, aligned)                        logged BEFORE the block is given back
//   sub_140cde4a0  MemoryManager::Realloc(mm, old, size, align, aligned)      old block before, new block after
// So for one address the ring always has a free before the next allocation. The only shared write on the hot path is one
// interlocked index. <entries> is rounded up to a power of two (default 1M = 32 MB, limits 64K..64M); <frames> = callers kept
// per record, 1..4 (default 4; 1 = the direct caller only, which needs no stack walk and is the cheapest).
// If an entry starts with an instruction this file cannot move, NOTHING is hooked and it says so.
// Limits: what the game frees past these three functions is not seen; a record can be torn if the crash hits while it is
// written; a block older than the ring has no history.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace heaplog {
enum Kind : unsigned { ALLOC = 1, FREE = 2, REFREE = 3, REALLOC = 4 };   // REFREE / REALLOC: old and new block of a Realloc
struct Rec {
    unsigned long long ptr;
    unsigned size;            // 0 for a free
    unsigned tid_kind;        // thread id << 4 | kind (a thread id is a multiple of 4 far below 2^28)
    unsigned at[4];           // callers, as offsets from our image (0: none or outside it)
};
static_assert(sizeof(Rec) == 32, "one record is half a cache line");
static Rec* g_ring;
static unsigned long long g_mask;
static volatile LONG64 g_next;
static unsigned g_frames = 4;
static ULONG_PTR g_image, g_image_end;
static bool g_on;

typedef void* (*AllocFn)(char*, unsigned long long, unsigned, bool);
typedef void (*FreeFn)(char*, void*, bool);
typedef void* (*ReallocFn)(char*, void*, unsigned long long, unsigned, unsigned char);
static AllocFn o_alloc;
static FreeFn o_free;
static ReallocFn o_realloc;

static __forceinline void put(Kind k, void* p, unsigned long long size, void* ret) {
    Rec& r = g_ring[(unsigned long long)(_InterlockedIncrement64(&g_next) - 1) & g_mask];
    r.ptr = (unsigned long long)p;
    r.size = size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned)size;
    r.tid_kind = GetCurrentThreadId() << 4 | k;
    void* a[4] = {ret, nullptr, nullptr, nullptr};
    if (g_frames > 1) RtlCaptureStackBackTrace(1, g_frames, a, nullptr);   // 1: without the hook itself
    for (int i = 0; i < 4; ++i)
        r.at[i] = (ULONG_PTR)a[i] >= g_image && (ULONG_PTR)a[i] < g_image_end ? (unsigned)((ULONG_PTR)a[i] - g_image) : 0;
}
static __declspec(noinline) void* h_alloc(char* mm, unsigned long long size, unsigned align, bool aligned) {
    void* p = o_alloc(mm, size, align, aligned);
    if (p) put(ALLOC, p, size, _ReturnAddress());
    return p;
}
static __declspec(noinline) void h_free(char* mm, void* p, bool aligned) {
    if (p) put(FREE, p, 0, _ReturnAddress());
    o_free(mm, p, aligned);
}
static __declspec(noinline) void* h_realloc(char* mm, void* old, unsigned long long size, unsigned align, unsigned char aligned) {
    if (old) put(REFREE, old, 0, _ReturnAddress());
    void* p = o_realloc(mm, old, size, align, aligned);
    if (p) put(REALLOC, p, size, _ReturnAddress());
    else if (old && size) put(REALLOC, old, 0, _ReturnAddress());          // it failed: the old block stays (size not known)
    return p;
}

// ---- moving the first instructions ----
// length of the instruction at p, or 0 when it is not one of the kinds a function entry of ours starts with.
// rel = offset of a 32-bit displacement relative to the instruction's end (rip operand or jcc rel32), 0 = none
static unsigned length(const unsigned char* p, unsigned* rel) {
    unsigned i = 0;
    *rel = 0;
    if (p[i] >= 0x40 && p[i] <= 0x4F) ++i;                                   // REX
    unsigned char op = p[i++];
    if (op >= 0x50 && op <= 0x5F) return i;                                  // push / pop
    unsigned imm = 0;
    if (op == 0x0F) {
        op = p[i++];
        if (op >= 0x80 && op <= 0x8F) { *rel = i; return i + 4; }            // jcc rel32
        if (op != 0xB6 && op != 0xB7) return 0;                              // movzx only
    } else if (op == 0x80 || op == 0x83) imm = 1;                            // group 1, imm8
    else if (op == 0x81) imm = 4;                                            // group 1, imm32
    else if (op != 0x8B && op != 0x89 && op != 0x8A && op != 0x88 && op != 0x8D && op != 0x33 && op != 0x31 && op != 0x85 &&
             op != 0x84 && op != 0x3B && op != 0x39)
        return 0;                                                            // mov, lea, xor, test, cmp
    unsigned char m = p[i++], mod = m >> 6, rm = m & 7;
    if (mod != 3) {
        if (rm == 4) {
            unsigned char sib = p[i++];
            if (mod == 0 && (sib & 7) == 5) i += 4;
        } else if (mod == 0 && rm == 5) { *rel = i; i += 4; }
        if (mod == 1) i += 1;
        if (mod == 2) i += 4;
    }
    return i + imm;
}
static bool fits(long long d) { return d >= -0x7FFFFFFFll && d <= 0x7FFFFFFFll; }
static unsigned char* near_page(const unsigned char* at) {                   // one executable page within 2 GB of the image
    for (ULONG_PTR d = 0x10000; d < 0x70000000; d += 0x10000) {
        ULONG_PTR lo = (g_image & ~0xFFFFull) - d, hi = ((g_image_end + 0xFFFF) & ~0xFFFFull) + d;
        for (int k = 0; k < 2; ++k)
            if (void* p = VirtualAlloc((void*)(k ? hi : lo), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
                if (fits((long long)p - (long long)at)) return (unsigned char*)p;
                VirtualFree(p, 0, MEM_RELEASE);
            }
    }
    return nullptr;
}
struct Patch {
    unsigned char* at;
    unsigned char code[5];
    void* original;
};
// builds [moved instructions][jmp rest] and [jmp hook] at *stub; nothing in the image is changed here
static bool prepare(unsigned char* fn, void* hook, unsigned char** stub, Patch* out) {
    unsigned char* s = *stub;
    unsigned n = 0;
    out->original = s;
    while (n < 5) {
        if (fn[n] >= 0x70 && fn[n] <= 0x7F) {                                // jcc rel8: becomes jcc rel32
            const unsigned char* to = fn + n + 2 + (signed char)fn[n + 1];
            long long nd = (long long)to - (long long)(s + 6);
            if (!fits(nd) || (to >= fn && to < fn + 24)) return false;
            int d = (int)nd;
            s[0] = 0x0F;
            s[1] = (unsigned char)(fn[n] + 0x10);
            memcpy(s + 2, &d, 4);
            s += 6;
            n += 2;
            continue;
        }
        unsigned rel, len = length(fn + n, &rel);
        if (!len) return false;
        memcpy(s, fn + n, len);
        if (rel) {
            // the displacement counts from the end of the instruction, and the instruction moved by (s - (fn + n))
            int d;
            memcpy(&d, fn + n + rel, 4);
            long long nd = (long long)d + (long long)(fn + n) - (long long)s;
            if (!fits(nd)) return false;
            // a jump back into the moved bytes would land in the patch
            if (fn[n] == 0x0F && fn + n + len + d >= fn && fn + n + len + d < fn + 24) return false;
            d = (int)nd;
            memcpy(s + rel, &d, 4);
        }
        s += len;
        n += len;
    }
    auto jmp = [&](const void* to) {                                         // jmp [rip+0] ; address
        static const unsigned char op[6] = {0xFF, 0x25, 0, 0, 0, 0};
        memcpy(s, op, 6);
        memcpy(s + 6, &to, 8);
        s += 14;
    };
    jmp(fn + n);
    unsigned char* entry = s;
    jmp(hook);
    long long d = (long long)entry - (long long)(fn + 5);
    if (!fits(d)) return false;
    out->at = fn;
    out->code[0] = 0xE9;
    int d32 = (int)d;
    memcpy(out->code + 1, &d32, 4);
    *stub = s;
    return true;
}
// names: the map's address -> name table. Call before the static initialisers: one thread, every game allocation is covered
template <class Names>
static bool install(const char* spec, const Names& names) {
    if (!spec || !*spec || spec[0] == '0') return false;
    unsigned long long want = strtoull(spec, nullptr, 0), n = 1ull << 16;
    if (want < 2) want = 1ull << 20;
    while (n < want && n < (1ull << 26)) n <<= 1;
    if (const char* c = strchr(spec, ',')) {
        int f = atoi(c + 1);
        if (f >= 1 && f <= 4) g_frames = (unsigned)f;
    }
    g_image = (ULONG_PTR)GetModuleHandleA(nullptr);
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(g_image + ((const IMAGE_DOS_HEADER*)g_image)->e_lfanew);
    g_image_end = g_image + nt->OptionalHeader.SizeOfImage;
    const char* fn[3] = {"sub_140cde250", "sub_140cde6a0", "sub_140cde4a0"};
    void* hook[3] = {(void*)h_alloc, (void*)h_free, (void*)h_realloc};
    unsigned char* at[3] = {};
    for (int i = 0; i < 3; ++i)
        for (const auto& kv : names)
            if (kv.second == fn[i]) { at[i] = (unsigned char*)kv.first; break; }
    Patch p[3];
    unsigned char* page = at[0] ? near_page(at[0]) : nullptr;
    unsigned char* stub = page;
    for (int i = 0; i < 3; ++i)
        if (!at[i] || !page || !prepare(at[i], hook[i], &stub, &p[i])) {
            fprintf(stderr, "boot: heaplog: OFF, %s %s\n", fn[i],
                    !at[i] ? "is not in the map" : !page ? "has no room for a stub near it" : "starts with an instruction that cannot be moved");
            return false;
        }
    g_ring = (Rec*)VirtualAlloc(nullptr, (SIZE_T)(n * sizeof(Rec)), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_ring) { fprintf(stderr, "boot: heaplog: OFF, no memory for %llu records\n", n); return false; }
    g_mask = n - 1;
    o_alloc = (AllocFn)p[0].original;
    o_free = (FreeFn)p[1].original;
    o_realloc = (ReallocFn)p[2].original;
    DWORD old;
    VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old);
    for (int i = 0; i < 3; ++i) {
        VirtualProtect(p[i].at, 5, PAGE_EXECUTE_READWRITE, &old);
        memcpy(p[i].at, p[i].code, 5);
        VirtualProtect(p[i].at, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p[i].at, 5);
    }
    g_on = true;
    fprintf(stderr, "boot: heaplog: on, %llu records (%llu MB), %u caller(s) each; the allocator itself is unchanged\n", n,
            n * sizeof(Rec) >> 20, g_frames);
    return true;
}

// ---- for the crash reporter (allocates nothing) ----
static unsigned long long g_stop;                                            // index after the last record at the crash
static unsigned long long first() { return g_stop > g_mask + 1 ? g_stop - (g_mask + 1) : 0; }
static bool is_alloc(const Rec& r) { return (r.tid_kind & 15) == ALLOC || (r.tid_kind & 15) == REALLOC; }
template <class Name>
static void print_rec(unsigned long long i, Name name, FILE* out) {
    const Rec& r = g_ring[i & g_mask];
    static const char* kn[] = {"?", "allocated", "FREED", "freed by a realloc", "allocated by a realloc"};
    unsigned k = r.tid_kind & 15;
    fprintf(out, "boot:         %10llu events ago: %s", g_stop - i, kn[k <= 4 ? k : 0]);
    if (is_alloc(r)) fprintf(out, " size %#x", r.size);
    fprintf(out, " by thread %u at", r.tid_kind >> 4);
    for (int f = 0; f < 4 && r.at[f]; ++f) fprintf(out, " %s", name((void*)(g_image + r.at[f])).c_str());
    fprintf(out, "\n");
}
static bool known(unsigned long long v) {
    if (!g_on || v < 0x10000) return false;
    for (unsigned long long i = g_stop, lo = first(); i-- > lo;) {
        const Rec& r = g_ring[i & g_mask];
        if (r.ptr <= v && v < r.ptr + (is_alloc(r) && r.size ? r.size : 1)) return true;
    }
    return false;
}
// the block that contains v by its newest allocation record: its events, newest first, and the direct neighbours
template <class Name>
static bool print_block(unsigned long long v, Name name, FILE* out) {
    if (!g_on || v < 0x10000) return false;
    unsigned long long lo = first(), hit = ~0ull, block = 0, size = 0;
    for (unsigned long long i = g_stop; i-- > lo;) {
        const Rec& r = g_ring[i & g_mask];
        if (is_alloc(r) && r.ptr <= v && v < r.ptr + (r.size ? r.size : 1)) { hit = i; block = r.ptr; size = r.size; break; }
    }
    if (hit == ~0ull)                                                        // no allocation left in the ring, but maybe a free
        for (unsigned long long i = g_stop; i-- > lo;)
            if (g_ring[i & g_mask].ptr == v) { hit = i; block = v; break; }
    if (hit == ~0ull) return false;
    static unsigned long long done[32];                                      // several registers often point into one block
    static int ndone;
    for (int i = 0; i < ndone; ++i)
        if (done[i] == block) { fprintf(out, "boot:       heaplog: %#llx = block %#llx + %#llx, see above\n", v, block, v - block); return true; }
    if (ndone < 32) done[ndone++] = block;
    int shown = 0, frees_in_a_row = 0;
    bool last_free = false, twice = false, live = false, state = false;
    unsigned long long below = 0, above = ~0ull;
    for (unsigned long long i = g_stop; i-- > lo;) {
        const Rec& r = g_ring[i & g_mask];
        if (r.ptr == block) {
            bool fr = !is_alloc(r);
            if (!state) { live = !fr; state = true; }
            if (fr && last_free) { twice = true; ++frees_in_a_row; }
            last_free = fr;
            if (shown < 12) {
                if (!shown) fprintf(out, "boot:       heaplog: %#llx = block %#llx + %#llx, size %#llx, %s\n", v, block, v - block, size,
                                    live ? "live" : "FREED (its last event is a free)");
                print_rec(i, name, out);
            }
            ++shown;
        } else if (r.ptr < block && r.ptr > below) below = r.ptr;
        else if (r.ptr > block && r.ptr < above) above = r.ptr;
    }
    if (shown > 12) fprintf(out, "boot:         ... %d older events\n", shown - 12);
    if (twice) fprintf(out, "boot:         FREED TWICE without an allocation between (%d time(s))\n", frees_in_a_row);
    // the neighbours: a write past the end of the block below lands on the first bytes of this one
    for (int k = 0; k < 2; ++k) {
        unsigned long long n = k ? above : below;
        if (!n || n == ~0ull) continue;
        for (unsigned long long i = g_stop; i-- > lo;) {
            const Rec& r = g_ring[i & g_mask];
            if (r.ptr != n) continue;
            unsigned long long sz = 0;
            for (unsigned long long j = i + 1; j-- > lo;)
                if (g_ring[j & g_mask].ptr == n && is_alloc(g_ring[j & g_mask])) { sz = g_ring[j & g_mask].size; break; }
            fprintf(out, "boot:       heaplog: neighbour %s %#llx, size %#llx, %s, %#llx bytes %s\n", k ? "above" : "below", n, sz,
                    is_alloc(r) ? "live" : "freed", k ? n - (block + size) : block - (n + sz),
                    k ? "after this block" : "between its end and this block");
            print_rec(i, name, out);
            break;
        }
    }
    return true;
}
// call once at the start of a crash report: later events (the reporter's own threads go on) do not move the picture
static void freeze(FILE* out) {
    if (!g_on || g_stop) return;
    g_stop = (unsigned long long)g_next;
    fprintf(out, "boot:   heaplog: %llu events so far, the last %llu are kept\n", g_stop, g_stop - first());
}
}  // namespace heaplog
