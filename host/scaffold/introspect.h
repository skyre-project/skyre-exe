// introspect.h -- name what a register or stack value points at, for the boot host's crash reports (OUR scaffolding,
// GPL-3.0-or-later). The idea follows CrashLoggerSSE (alandtse/CrashLoggerSSE, MIT): every value of the crashing context
// is classified -- an address in our image (nearest map symbol), in a DLL (module+offset), a guard-heap block (live or
// freed, with the allocating / freeing stacks; scaffold/guardheap.h), or a readable object whose first qword is one of our
// vtable copies (vtbl_<retail VA>: the class from CommonLib's vtable names, project-internal tooling, read on
// first use). For form-like classes the form ID (+0x14) and form type (+0x1A) follow; for Ni/BS scene objects the node
// name (NiObjectNET::name, +0x10). The code is ours; no CrashLoggerSSE code is used.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include "guardheap.h"
#include "heaplog.h"

namespace introspect {
static std::unordered_map<unsigned long long, std::string>* g_vt;   // retail vtable VA -> class name

static bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (!p || !VirtualQuery(p, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return (const char*)p + n <= (const char*)mi.BaseAddress + mi.RegionSize;
}
static void load_vtables() {
    if (g_vt) return;
    g_vt = new std::unordered_map<unsigned long long, std::string>();
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string dir = exe;
    // decomp/out/<exe>.exe -> ../../project-internal tooling (the repo layout); HOST_NAMES overrides
    for (int up = 0; up < 3; ++up) dir = dir.substr(0, dir.find_last_of("\\/"));
    std::string path = getenv("HOST_NAMES") ? getenv("HOST_NAMES") : dir + "\\analysis\\names\\commonlib_names.csv";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long va;
        char kind[16], name[256];
        if (sscanf(line, "%llx,%15[^,],%255[^,]", &va, kind, name) == 3 && !strcmp(kind, "vtable")) {
            char* br = strchr(name, '[');
            if (br && br[1] == '0') *br = 0;            // "TESObjectREFR[0]" -> primary vtable
            else if (br) continue;
            (*g_vt)[va] = name;
        }
    }
    fclose(f);
}
// the class of an object whose first qword is a vtable copy in our image ("vtbl_<va>"), else ""
template <class NearSym>
static std::string class_of(const void* obj, NearSym near_sym) {
    if (!readable(obj, 8)) return "";
    void* vt = *(void* const*)obj;
    std::string s = near_sym(vt);
    if (s.compare(0, 5, "vtbl_")) return "";
    if (s.find('+') != std::string::npos) return "";   // not the start of a vtable
    unsigned long long va = strtoull(s.c_str() + 5, nullptr, 16);
    load_vtables();
    auto it = g_vt->find(va);
    return it != g_vt->end() ? it->second : s;
}
static bool form_like(const std::string& c) {
    static const char* pre[] = {"TES", "BGS", "Actor", "Character", "PlayerCharacter", "Projectile", "Hazard", "Explosion",
                                "ArrowProjectile", "MissileProjectile", "BarrierProjectile", "ConeProjectile", "Script",
                                "EffectSetting", "SpellItem", "EnchantmentItem", "AlchemyItem", "IngredientItem", "ScrollItem"};
    for (const char* p : pre)
        if (!c.compare(0, strlen(p), p)) return true;
    return false;
}
// one line describing v, or "" when there is nothing to say (small integers, unmapped values)
template <class NearSym>
static std::string describe(unsigned long long v, NearSym near_sym) {
    if (v < 0x10000) return "";
    char b[600];
    if (guardheap::owns((void*)v)) {
        std::string g = guardheap::describe((void*)v);
        // the object it holds, when the block is live and v is its start
        std::string c = class_of((void*)v, near_sym);
        return c.empty() ? g : g + ", a " + c;
    }
    std::string sym = near_sym((void*)v);
    if (!sym.empty()) return sym;
    HMODULE m = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)v, &m) && m) {
        char path[MAX_PATH];
        DWORD n = GetModuleFileNameA(m, path, MAX_PATH);
        const char* base = n ? strrchr(path, '\\') : NULL;
        snprintf(b, sizeof b, "%s+0x%llx", base ? base + 1 : "?", v - (unsigned long long)m);
        return b;
    }
    if (!readable((void*)v, 8)) return (v & 7) ? "unaligned, not mapped" : "not mapped";
    std::string c = class_of((void*)v, near_sym);
    if (c.empty()) return "";
    std::string out = "a " + c;
    if (form_like(c) && readable((const char*)v + 0x14, 8)) {
        snprintf(b, sizeof b, " (form %08x, type %u)", *(const unsigned*)((const char*)v + 0x14), *((const unsigned char*)v + 0x1A));
        out += b;
    } else if ((!c.compare(0, 2, "Ni") || !c.compare(0, 2, "BS")) && readable((const char*)v + 0x10, 8)) {
        const char* nm = *(const char* const*)((const char*)v + 0x10);
        if (nm && readable(nm, 1)) {
            char s[80];
            size_t i = 0;
            for (; i < sizeof s - 1 && readable(nm + i, 1) && nm[i] >= 0x20 && nm[i] < 0x7f; ++i) s[i] = nm[i];
            s[i] = 0;
            if (i) { snprintf(b, sizeof b, " \"%s\"", s); out += b; }
        }
    }
    return out;
}
// the crashing context: every general register, then the first stack slots
template <class NearSym, class Name>
static void report(const CONTEXT* c, NearSym near_sym, Name name, FILE* out, int stack_slots = 32) {
    const char* rn[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    unsigned long long rv[] = {c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->R8, c->R9, c->R10, c->R11, c->R12,
                               c->R13, c->R14, c->R15};
    fprintf(out, "boot:   introspection:\n");
    heaplog::freeze(out);
    for (int i = 0; i < 15; ++i) {
        std::string d = describe(rv[i], near_sym);
        if (d.empty()) {   // an object whose vtable was overwritten has no description, but its block may have a history
            if (heaplog::known(rv[i])) fprintf(out, "boot:     %-3s %016llx  (no known object)\n", rn[i], rv[i]);
            heaplog::print_block(rv[i], name, out);
            continue;
        }
        fprintf(out, "boot:     %-3s %016llx  %s\n", rn[i], rv[i], d.c_str());
        heaplog::print_block(rv[i], name, out);
        if (guardheap::owns((void*)rv[i])) guardheap::print_block((void*)rv[i], name, out);
    }
    const unsigned long long* sp = (const unsigned long long*)c->Rsp;
    for (int i = 0; i < stack_slots && readable(sp + i, 8); ++i) {
        std::string d = describe(sp[i], near_sym);
        if (d.empty()) continue;
        fprintf(out, "boot:     [rsp+%02x] %016llx  %s\n", i * 8, sp[i], d.c_str());
        if (guardheap::owns((void*)sp[i])) guardheap::print_block((void*)sp[i], name, out);
    }
    guardheap::stats(out);
}
}  // namespace introspect
