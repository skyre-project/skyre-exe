// pex_list.cpp -- runnable host #4: parse compiled Papyrus scripts (.pex) with the engine's OWN loader
// (BSScript::CompiledScriptLoader, reconstructed) reading them out of "Skyrim - Misc.bsa" through
// BSResource, and dump what it built. Oracle: project-internal tooling --summary.
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does (project-internal tooling
// 01-pex-scope.md, recipe A):
//   * BSResource::Initialize + archive registration through a LooseFileLocation("data\"), as bsr_extract,
//   * the static initialiser sub_1400fe380 (the empty state name the loader compares against),
//   * a BSScript::ErrorLogger (ctor sub_141499c90) whose Log slot prints to stderr,
//   * a SkyrimScript::Store built inline as the VM does (0x1409d5760): vtable 0x14198cf18, refcount, empty
//     BSFixedString name -- it opens "Scripts/<name>.pex" through BSResource,
//   * CompiledScriptLoader ctor sub_1414a40b0(loader, logger, debug=1, docs=1), SetStore (slot 2), then per
//     script an UnlinkedTypes::Object (ctor sub_1414e2f40) filled by Load (slot 3) and destroyed (sub_1414db610).
// The object's member tables are hash tables, so every output line is prefixed with the object name and the
// file is meant to be SORTED before diffing (pex_oracle --summary prints the same lines).
// Usage (run from the game folder): pex_list <names.txt: one script name per line> <out.txt>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include <string>
#include <vector>

extern "C" {
extern char vtbl_1417ff6e0[];                       // BSResource::LooseFileLocation vftable
extern char vtbl_14198cf18[];                       // SkyrimScript::Store vftable
char sub_140ece070(unsigned char);                  // BSResource::Initialize
void sub_140eb0f90(void* fixedString, const char* s);
void* sub_140eb1040(void* dst, const void* src);    // BSFixedString copy
void* sub_14017eed0(void);                          // the empty BSFixedString
void sub_140ecf2e0(const char* archive, void* location, void* listener);
void* sub_14010b9f0(unsigned long long size);       // MemoryManager alloc
void sub_1400fe380(void);                           // static init: empty state name
void* sub_141499c90(void* logger);                  // BSScript::ErrorLogger ctor
void* sub_1414a40b0(void* loader, void* logger, bool debug, bool docs);
void* sub_1414e2f40(void* object);
void sub_1414db610(void* object);
}

static void lg_nop(void*) {}
static void lg_log(void*, const char* msg, unsigned sev) { fprintf(stderr, "papyrus sev%u: %s\n", sev, msg ? msg : ""); }
static void* g_logger_vt[3] = {(void*)&lg_nop, (void*)&lg_log, (void*)&lg_nop};

static const char* S(const char* base, size_t off) {
    const char* s = *(const char* const*)(base + off);
    return s ? s : "";
}

// BSTScatterTable-like: this+4 capacity, this+0x20 entries; an entry is occupied when its last qword (next) != 0
template <class F>
static void each(const char* tbl, unsigned stride, F f) {
    unsigned cap = *(const unsigned*)(tbl + 4);
    const char* e = *(const char* const*)(tbl + 0x20);
    for (unsigned i = 0; e && i < cap; ++i, e += stride)
        if (*(const unsigned long long*)(e + stride - 8)) f(e);
}

static std::string func_line(const std::string& obj, const std::string& name, const char* fn) {
    char buf[256];
    std::string params;
    unsigned np = *(const unsigned*)(fn + 0x38);
    for (unsigned i = 0; i < np; ++i) {
        if (i) params += ";";
        params += S(*(const char* const*)(fn + 0x48), 8 * i);
        params += " ";
        params += S(*(const char* const*)(fn + 0x28), 8 * i);
    }
    snprintf(buf, sizeof buf, " ret=%s native=%u global=%u uflags=%x locals=%u instrs=%u params=", S(fn, 0),
             *(const unsigned char*)(fn + 0x10), *(const unsigned char*)(fn + 0x11), *(const unsigned*)(fn + 0x18),
             *(const unsigned*)(fn + 0x78), *(const unsigned*)(fn + 0xa8));
    return obj + "|FUNC " + name + buf + params;
}

static void dump(const char* o, std::vector<std::string>& out) {
    std::string obj = S(o, 0x80);
    char buf[512];
    snprintf(buf, sizeof buf, "|OBJ parent=%s auto=%s uflags=%x", S(o, 0x88), S(o, 0x1c8), *(const unsigned*)(o + 0x98));
    out.push_back(obj + buf);
    each(o + 0xa8, 0x20, [&](const char* e) {
        snprintf(buf, sizeof buf, "|VAR %s %s uflags=%x", S(e, 0), S(e, 8), *(const unsigned*)(e + 0x10));
        out.push_back(obj + buf);
    });
    each(o + 0xd8, 0x18, [&](const char* e) {
        const char* p = *(const char* const*)(e + 8);
        snprintf(buf, sizeof buf, "|PROP %s %s mode=%u auto=%s uflags=%x", S(e, 0), S(p, 8), *(const unsigned*)p,
                 S(p, 0x20), *(const unsigned*)(p + 0x30));
        out.push_back(obj + buf);
        if (const char* g = *(const char* const*)(p + 0x10)) out.push_back(func_line(obj, std::string(S(e, 0)) + ".get", g));
        if (const char* s = *(const char* const*)(p + 0x18)) out.push_back(func_line(obj, std::string(S(e, 0)) + ".set", s));
    });
    for (size_t t : {(size_t)0x108, (size_t)0x138})
        each(o + t, 0x18, [&](const char* e) { out.push_back(func_line(obj, std::string("/") + S(e, 0), *(const char* const*)(e + 8))); });
    each(o + 0x168, 0x18, [&](const char* e) {
        std::string st = S(e, 0);
        const char* state = *(const char* const*)(e + 8);
        each(state + 8, 0x18, [&](const char* f) { out.push_back(func_line(obj, st + "/" + S(f, 0), *(const char* const*)(f + 8))); });
    });
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: pex_list <names.txt> <out.txt>\n"); return 2; }
    sub_140ece070(0);
    static char location[0x40];
    *(void**)location = vtbl_1417ff6e0;
    sub_140eb0f90(location + 0x10, "data\\");
    sub_140ecf2e0("Skyrim - Misc.bsa", location, NULL);
    sub_1400fe380();

    char* logger = (char*)calloc(1, 0xb0);
    sub_141499c90(logger);
    *(void***)logger = g_logger_vt;

    char* store = (char*)sub_14010b9f0(0x40);                 // inline Store ctor, as the VM does
    memset(store, 0, 0x40);
    *(void**)store = vtbl_14198cf18;
    sub_140eb1040(store + 0x30, sub_14017eed0());
    *(unsigned short*)(store + 0x38) = 0x0100;                // isOpen 0, ok 1
    ++*(unsigned*)(store + 8);

    char* loader = (char*)sub_14010b9f0(0x38);
    sub_1414a40b0(loader, logger, true, true);
    typedef void (*SetStoreFn)(void*, void* const*);
    (*(SetStoreFn*)(*(char**)loader + 0x10))(loader, (void* const*)&store);
    typedef bool (*LoadFn)(void*, const char*, void*);

    FILE* in = fopen(argv[1], "r");
    if (!in) { fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
    std::vector<std::string> lines;
    unsigned ok = 0, bad = 0;
    char name[512];
    while (fgets(name, sizeof name, in)) {
        size_t n = strcspn(name, "\r\n");
        name[n] = 0;
        if (!n) continue;
        char* obj = (char*)sub_14010b9f0(0x1d0);
        sub_1414e2f40(obj);
        if ((*(LoadFn*)(*(char**)loader + 0x18))(loader, name, obj)) ++ok; else { ++bad; fprintf(stderr, "Load(%s) = false\n", name); }
        dump(obj, lines);
        sub_1414db610(obj);
    }
    fclose(in);
    FILE* out = fopen(argv[2], "w");
    for (auto& l : lines) fprintf(out, "%s\n", l.c_str());
    fclose(out);
    printf("loaded %u scripts, %u failed, %zu lines\n", ok, bad, lines.size());
    return bad ? 1 : 0;
}
