// guardheap.h -- BOOT_GUARDHEAP=1[,<min>-<max>]: catch use-after-free and overruns of the GAME allocator (OUR scaffolding,
// GPL-3.0-or-later; not retail behaviour). Windows' page heap only sees the CRT heap, but the engine allocates its objects
// (forms, refs, actors, NiObjects ...) from its own MemoryManager pools. This replaces, at their entries in our image,
//   sub_140cde250  MemoryManager::Allocate(mm, size, align, aligned)
//   sub_140cde6a0  MemoryManager::Free(mm, p, aligned)
//   sub_140cde4a0  MemoryManager::Realloc(mm, old, size, align, aligned)
//   sub_140cddb50  MemoryManager::Size(mm, p)
// with a guard arena: every block gets its own committed pages and sits flush against the next, never-committed page
// (an overrun faults), a freed block's pages are DECOMMITTED and its address range is never handed out again, so the
// first touch of freed memory faults at the touching instruction. The last 4M blocks keep a record with the allocating
// and the freeing stack (6 frames each), which the crash reporter prints for any pointer into the arena (describe(),
// print_block()). Sizes outside [min, max] (hex; default all) use the CRT heap instead. Costs: at least one 4 KB page per
// live block and two system calls per allocation -- a debugging mode, expect the game to run slower and use more memory.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <string>

namespace guardheap {
// 1 TB of address space, reserved once, never reused (~128M allocations). NOT more: XAudio2 2.7 keeps 43-bit pointers (the
// old 8 TB user space), and a bigger reservation pushes its own heap above 8 TB, where it crashes (seen 2026-11-07)
static const unsigned long long ARENA = 1ull << 40;
static const unsigned long long PAGES = ARENA >> 12;
static const unsigned RING = 1u << 22;                    // block records kept (the oldest are overwritten)
struct Rec {
    unsigned long long ptr, first_page;
    unsigned size, tid_alloc, tid_free, freed;
    void* alloc_at[6];
    void* free_at[6];
};
static char* g_base;
static unsigned* g_page_rec;                              // per arena page: 1 + ring slot of the block starting there, else 0
static Rec* g_ring;
static volatile LONG64 g_next_page, g_next_rec, g_live, g_total, g_freed;
static unsigned long long g_min = 0, g_max = ~0ull;
static volatile LONG g_on;
// BOOT_GUARDHEAP_READS=1: freed blocks keep their pages (protected, not decommitted); a READ of a freed block is logged
// once per instruction and let through (the page turns read-only), a WRITE still faults into the crash reporter. Retail
// has benign stale reads (e.g. the navmesh obstacle task reading a freed parent's form ID, 2026-11-07) that otherwise stop
// the run before the corrupting write you are hunting. Costs the freed blocks' memory too.
static bool g_reads;
// BOOT_GUARDHEAP_FILL=<hex byte>: new blocks start filled with that byte instead of the fresh pages' zeros, so a field
// read before anything wrote it shows up as e.g. 0xcdcdcdcd (an uninitialised member). Without it a guarded run can
// HIDE such a bug: zeroed memory reads as a null pointer / zero count (2026-11-11, the route crash that only the normal
// heap reproduced).
static int g_fill = -1;

static bool committed(const void* p) {
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(p, &mi, sizeof mi) && mi.State == MEM_COMMIT;
}
static inline bool owns(const void* p) { return g_base && (const char*)p >= g_base && (const char*)p < g_base + ARENA; }
// the record of the block containing p (walks back to the block's first page), or null
static Rec* rec_of(const void* p) {
    if (!owns(p)) return nullptr;
    unsigned long long page = ((const char*)p - g_base) >> 12;
    for (unsigned k = 0; k < 4096 && k <= page; ++k) {
        unsigned* slot = &g_page_rec[page - k];
        if (!committed(slot) || !*slot) continue;
        Rec* r = &g_ring[*slot - 1];
        if (r->first_page != page - k) return nullptr;                 // its record was recycled by the ring
        if ((unsigned long long)p < r->ptr + r->size + 0x1000) return r;   // the block, or just past it (guard page)
        return nullptr;
    }
    return nullptr;
}
static void* alloc(unsigned long long size, unsigned align) {
    if (align < 16) align = 16;
    unsigned long long sz = size ? size : 1;
    unsigned long long pages = (sz + align + 0xFFF) >> 12;
    unsigned long long first = (unsigned long long)InterlockedAdd64(&g_next_page, (LONG64)pages + 1) - pages - 1;
    if ((first + pages + 1) > PAGES) return nullptr;
    char* p0 = g_base + (first << 12);
    if (!VirtualAlloc(p0, pages << 12, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
    char* p = (char*)(((ULONG_PTR)(p0 + (pages << 12)) - sz) & ~(ULONG_PTR)(align - 1));   // flush against the guard page
    unsigned slot = (unsigned)(InterlockedIncrement64(&g_next_rec) - 1) % RING;
    Rec* r = &g_ring[slot];
    r->ptr = (unsigned long long)p;
    r->first_page = first;
    r->size = (unsigned)size;
    r->tid_alloc = GetCurrentThreadId();
    r->tid_free = 0;
    r->freed = 0;
    memset(r->free_at, 0, sizeof r->free_at);
    RtlCaptureStackBackTrace(2, 6, r->alloc_at, NULL);
    if (g_fill >= 0) memset(p, g_fill, sz);
    unsigned* ps = &g_page_rec[first];
    VirtualAlloc((void*)((ULONG_PTR)ps & ~0xFFFull), 0x1000, MEM_COMMIT, PAGE_READWRITE);
    *ps = slot + 1;
    InterlockedIncrement64(&g_live);
    InterlockedIncrement64(&g_total);
    return p;
}
static void report_bad_free(const char* what, void* p) {
    fprintf(stderr, "boot: guardheap: %s %p\n", what, p);
    void* now[10];
    USHORT n = RtlCaptureStackBackTrace(2, 10, now, NULL);
    for (USHORT i = 0; i < n; ++i) fprintf(stderr, "boot:     at %p\n", now[i]);
    fflush(stderr);
}
static void release(void* p) {
    Rec* r = rec_of(p);
    if (!r) {                       // its record was recycled: still decommit what we can find (the page it is on)
        VirtualFree((void*)((ULONG_PTR)p & ~0xFFFull), 0x1000, MEM_DECOMMIT);
        return;
    }
    if (r->ptr != (unsigned long long)p) { report_bad_free(r->freed ? "free inside a FREED block:" : "free inside a live block:", p); return; }
    if (r->freed) { report_bad_free("DOUBLE FREE of", p); return; }
    r->freed = 1;
    r->tid_free = GetCurrentThreadId();
    RtlCaptureStackBackTrace(2, 6, r->free_at, NULL);
    char* first = g_base + (r->first_page << 12);
    unsigned long long end = (r->ptr + (r->size ? r->size : 1) + 0xFFF) & ~0xFFFull;
    if (g_reads) {   // keep the contents (a later stale read sees what retail would see); any touch faults
        DWORD old;
        VirtualProtect(first, end - (unsigned long long)first, PAGE_NOACCESS, &old);
    } else {
        VirtualFree(first, end - (unsigned long long)first, MEM_DECOMMIT);
    }
    InterlockedDecrement64(&g_live);
    InterlockedIncrement64(&g_freed);
}
static bool filtered() { return g_min != 0 || g_max != ~0ull; }

// ---- the four replaced entries (same signatures as ours) ----
static void* h_alloc(char*, unsigned long long size, unsigned align, bool aligned) {
    if (size >= g_min && size <= g_max)
        if (void* p = alloc(size, align)) return p;
    return aligned ? _aligned_malloc(size ? size : 1, align < 16 ? 16 : align) : malloc(size ? size : 1);
}
static void h_free(char*, void* p, bool aligned) {
    if (!p) return;
    if (owns(p)) { release(p); return; }
    // a CRT block from the size filter (or a failed arena allocation); blocks the original allocator made before the hooks
    // went in are leaked on purpose (handing them to the CRT would corrupt its heap)
    if (filtered()) { if (aligned) _aligned_free(p); else free(p); }
}
static unsigned long long h_size(char*, void* p) {
    if (owns(p)) { Rec* r = rec_of(p); return r ? r->size : 0; }
    return p && filtered() ? _msize(p) : 0;
}
static void* h_realloc(char* mm, void* old, unsigned long long size, unsigned align, unsigned char aligned) {
    void* n = h_alloc(mm, size, align, aligned != 0);
    if (old && n) {
        unsigned long long os = h_size(mm, old);
        memcpy(n, old, os < size ? os : size);
        h_free(mm, old, aligned != 0);
    }
    return n;
}

static void jmp_to(void* at, void* to) {   // mov rax, imm64 ; jmp rax (12 bytes)
    unsigned char code[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    memcpy(code + 2, &to, 8);
    DWORD old;
    VirtualProtect(at, sizeof code, PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, code, sizeof code);
    VirtualProtect(at, sizeof code, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof code);
}
// names: the map's address -> name table; install before the static initialisers so every game allocation is covered
template <class Names>
static bool install(const char* spec, const Names& names) {
    if (!spec || !*spec || spec[0] == '0') return false;
    if (const char* c = strchr(spec, ',')) sscanf(c + 1, "%llx-%llx", &g_min, &g_max);
    if (const char* rd = getenv("BOOT_GUARDHEAP_READS")) g_reads = rd[0] == '1';
    if (const char* fl = getenv("BOOT_GUARDHEAP_FILL")) if (*fl) g_fill = (int)(strtoul(fl, nullptr, 16) & 0xff);
    g_base = (char*)VirtualAlloc(NULL, ARENA, MEM_RESERVE, PAGE_NOACCESS);
    g_page_rec = (unsigned*)VirtualAlloc(NULL, PAGES * sizeof(unsigned), MEM_RESERVE, PAGE_READWRITE);
    g_ring = (Rec*)VirtualAlloc(NULL, (SIZE_T)RING * sizeof(Rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_base || !g_page_rec || !g_ring) { fprintf(stderr, "boot: guardheap: cannot reserve the arena\n"); return false; }
    const char* want[4] = {"sub_140cde250", "sub_140cde6a0", "sub_140cde4a0", "sub_140cddb50"};
    void* hooks[4] = {(void*)h_alloc, (void*)h_free, (void*)h_realloc, (void*)h_size};
    int done = 0;
    for (int i = 0; i < 4; ++i)
        for (const auto& kv : names)
            if (kv.second == want[i]) { jmp_to((void*)kv.first, hooks[i]); ++done; break; }
    fprintf(stderr, "boot: guardheap: %d/4 allocator entries redirected, arena %p (1 TB reserved), sizes %llx-%llx\n", done,
            g_base, g_min, g_max);
    g_on = done == 4;
    return g_on != 0;
}
// ---- for the crash reporter ----
static std::string describe(const void* p) {
    if (!owns(p)) return "";
    Rec* r = rec_of(p);
    char b[256];
    if (!r) return "guard arena: no known block (a guard page, or a block whose record was recycled)";
    long long off = (long long)((const char*)p - (const char*)r->ptr);
    snprintf(b, sizeof b, "%s guard block %p+%#llx of size %#x%s", r->freed ? "FREED" : "live", (void*)r->ptr,
             (unsigned long long)off, r->size, off < 0 || (unsigned long long)off >= r->size ? " (OUT OF BOUNDS)" : "");
    return b;
}
template <class Name>
static void print_block(const void* p, Name name, FILE* out) {
    Rec* r = rec_of(p);
    if (!r) return;
    fprintf(out, "boot:       allocated by thread %u at:", r->tid_alloc);
    for (int i = 0; i < 6 && r->alloc_at[i]; ++i) fprintf(out, " %s", name(r->alloc_at[i]).c_str());
    fprintf(out, "\n");
    if (r->freed) {
        fprintf(out, "boot:       FREED by thread %u at:", r->tid_free);
        for (int i = 0; i < 6 && r->free_at[i]; ++i) fprintf(out, " %s", name(r->free_at[i]).c_str());
        fprintf(out, "\n");
    }
}
// first-chance handler for BOOT_GUARDHEAP_READS (register it AFTER the crash reporter's first-chance handler, so it runs
// before it): a read fault on a FREED arena block is logged (first time per faulting instruction, up to 300 sites) and
// resumed with the block's page made read-only; everything else goes on to the crash reporter
static std::string (*g_name)(void*);
static LONG CALLBACK stale_read_veh(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    void* a = (void*)er->ExceptionInformation[1];
    if (!owns(a)) return EXCEPTION_CONTINUE_SEARCH;
    Rec* r = rec_of(a);
    if (!r || !r->freed || (unsigned long long)a >= r->ptr + r->size) return EXCEPTION_CONTINUE_SEARCH;
    DWORD old;
    if (!VirtualProtect((void*)((ULONG_PTR)a & ~0xFFFull), 0x1000, PAGE_READONLY, &old)) return EXCEPTION_CONTINUE_SEARCH;
    static void* seen[300];
    static volatile LONG nseen;
    void* ip = (void*)ep->ContextRecord->Rip;
    bool fresh = true;
    for (LONG i = 0; i < nseen && i < 300; ++i)
        if (seen[i] == ip) { fresh = false; break; }
    if (fresh) {
        LONG k = InterlockedIncrement(&nseen) - 1;
        if (k < 300) {
            seen[k] = ip;
            std::string at = g_name ? g_name(ip) : "";
            fprintf(stderr, "boot: guardheap: stale READ of FREED block %p+%#llx (size %#x) at %p %s; freed at:", (void*)r->ptr,
                    (unsigned long long)((char*)a - (char*)r->ptr), r->size, ip, at.c_str());
            for (int i = 0; i < 6 && r->free_at[i]; ++i) fprintf(stderr, " %s", g_name ? g_name(r->free_at[i]).c_str() : "?");
            fprintf(stderr, "\n");
            fflush(stderr);
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void stats(FILE* out) {
    if (g_on) fprintf(out, "boot: guardheap: %lld live, %lld freed, %lld allocated in all\n", g_live, g_freed, g_total);
}
}  // namespace guardheap
