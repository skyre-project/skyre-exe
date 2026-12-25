// form_list.cpp -- runnable host #5: load real records of Skyrim.esm into real TESForm objects with the
// engine's own code (form factory + TESDataHandler::LoadForm + each class's Load) and dump what the
// objects hold. Oracle: project-internal tooling (reads the same subrecords from the documented format).
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does (project-internal tooling
// 02-load-host-scope.md, recipe B):
//   * the per-type factory registrations the CRT would run as static initialisers (sub_14001d160 GLOB, ...),
//   * BSResource::Initialize (sub_140ece070), as the engine's startup runs it before the data handler,
//   * the TESDataHandler singleton built in its static storage (ctor sub_1401b6290) with its "loading" byte,
//   * Skyrim.esm opened as esm_list does (signature-table fill, TESFile ctor, compile index 0, OpenTES),
//   * the walk sub_1401c0c70 does: NextForm(skipIgnored=1, with subrecords); top-level GRUPs of other record
//     types are skipped with SkipGroup; each starter record goes through LoadForm (sub_1401c1050), the form is
//     looked up by formID (sub_1401e5860) and dumped.
// Output, one line per form (sort before diffing; flags printed as (formFlags & ~8)):
//   <SIG> <formID> <flags> <type-specific fields>
// Usage: form_list <absolute Data dir with trailing \> <out.txt>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include <string>
#include <vector>
#include "global_names.h"  // global names

extern "C" {
extern char DAT_142078218[];          // record-signature table (0x8A x 24)
extern unsigned char DAT_1421a3c74;
extern char DAT_1421a2890[];          // TESDataHandler static storage
extern void* DAT_14219ded8;           // TESDataHandler singleton pointer
void* sub_14010b9f0(unsigned long long size);
void* sub_1401c9b20(void* self, const char* dir, const char* name, unsigned bufSize, int mode, void* parent);
void sub_1401cc6c0(void* self, unsigned char compileIndex);
bool sub_1401ca460(void* self, int mode, int forceWrite);
bool sub_1401cd400(void* self, int skipIgnored, int noSubrecords);   // NextForm
bool sub_1401ccee0(void* self);                                       // SkipGroup
void sub_1401cac40(void* self, int flag);
char* sub_1401b6290(char* self);                                      // TESDataHandler ctor
char sub_1401c1050(void* dh, void* file, char a3, void* existing, char a5);   // TESDataHandler::LoadForm
void* sub_1401e5860(unsigned formID);                                 // TESForm::LookupByID
char sub_140ece070(unsigned char);                                    // BSResource::Initialize
// factory registrations (static initialisers of the starter types)
void sub_14001d160(); void sub_14001ef60(); void sub_140019810(); void sub_14001ea60(); void sub_14001f730();
void sub_14001ccb0(); void sub_14001f4b0(); void sub_14001efe0(); void sub_14001ee70(); void sub_14001eaa0();
void sub_14001c550(); void sub_1400164c0(); void sub_14001ccf0(); void sub_14001c5e0(); void sub_14001a430();
void sub_1400195a0(); void sub_14001e9e0(); void sub_14001c070();
}

static const char* const STARTER[] = {"GLOB", "KYWD", "LCRT", "AACT", "VTYP", "MUSC", "RELA", "MOVT", "EQUP",
                                      "ASTP", "FLST", "OTFT", "REVB", "MATT", "LTEX", "ECZN", "SOUN", "ASPC"};
static bool starter(unsigned sig) {
    for (const char* s : STARTER) if (!memcmp(&sig, s, 4)) return true;
    return false;
}

template <class T> static T F(const char* p, size_t off) { T v; memcpy(&v, p + off, sizeof v); return v; }
static const char* str(const char* p, size_t off) { const char* s = F<const char*>(p, off); return s ? s : ""; }
static std::string hx(unsigned long long v) { char b[32]; snprintf(b, sizeof b, "%llx", v); return b; }
static std::string fbits(const char* p, size_t off) { return hx(F<unsigned>(p, off)); }   // floats as raw bits
// BSTArray<u64 formID> {data*, u32 cap, pad, u32 size}
static std::string idarray(const char* p, size_t off) {
    const unsigned long long* d = F<const unsigned long long*>(p, off);
    unsigned n = F<unsigned>(p, off + 0x10);
    std::string s = "[";
    for (unsigned i = 0; i < n && d; ++i) { if (i) s += ","; s += hx((unsigned)d[i]); }
    return s + "]";
}
static std::string eid(const char* form) {
    typedef const char* (*GetEid)(const void*);
    if (getenv("FORM_DEBUG")) {
        char* base = (char*)GetModuleHandleA(NULL);
        char* vt = *(char* const*)form;
        fprintf(stderr, "eid: form=%p type=%02x vt rva=%llx slot50=%p (rva %llx)\n", (void*)form, (unsigned)(unsigned char)form[0x1a],
                (unsigned long long)(vt - base), *(void**)(vt + 50 * 8), (unsigned long long)(*(char**)(vt + 50 * 8) - base));
        for (int i = 0; i < 0x28; i += 8) fprintf(stderr, "  +%02x %016llx\n", i, *(const unsigned long long*)(form + i));
        fflush(stderr);
    }
    const char* e = (*(GetEid*)(*(char* const*)form + 50 * 8))(form);
    return e && *e ? e : "-";
}

static std::string fields(const char* f, const char* sig) {
    std::string s;
    auto add = [&](const char* k, const std::string& v) { s += " "; s += k; s += "="; s += v; };
    auto obnd = [&]() { std::string b; for (int i = 0; i < 6; ++i) { if (i) b += ","; b += std::to_string(F<short>(f, 0x20 + 2 * i)); } add("obnd", b); };
    if (!strcmp(sig, "GLOB")) { add("eid", eid(f)); add("fnam", hx(F<unsigned char>(f, 0x30))); add("fltv", fbits(f, 0x34)); }
    else if (!strcmp(sig, "KYWD") || !strcmp(sig, "LCRT") || !strcmp(sig, "AACT")) add("eid", eid(f));
    else if (!strcmp(sig, "VTYP")) { add("eid", eid(f)); add("dnam", hx(F<unsigned char>(f, 0x20))); }
    else if (!strcmp(sig, "MUSC")) {
        add("eid", eid(f)); add("fnam", hx(F<unsigned>(f, 0x28))); add("pri", hx(F<unsigned char>(f, 0x2c)));
        add("duck", hx(F<unsigned short>(f, 0x2e))); add("wnam", fbits(f, 0x30)); add("tnam", idarray(f, 0x50));
    } else if (!strcmp(sig, "RELA")) {
        add("parent", hx((unsigned)F<unsigned long long>(f, 0x20))); add("child", hx((unsigned)F<unsigned long long>(f, 0x28)));
        add("assoc", hx((unsigned)F<unsigned long long>(f, 0x30))); add("rank", hx(F<unsigned>(f, 0x38)));
    } else if (!strcmp(sig, "MOVT")) {
        add("mnam", str(f, 0x20));
        std::string v; for (int i = 0; i < 11; ++i) { if (i) v += ","; v += fbits(f, 0x28 + 4 * i); } add("sped", v);
        add("inam", fbits(f, 0x54) + "," + fbits(f, 0x58) + "," + fbits(f, 0x5c));
    } else if (!strcmp(sig, "EQUP")) { add("data", hx(F<unsigned>(f, 0x38))); add("pnam", idarray(f, 0x20)); }
    else if (!strcmp(sig, "ASTP")) {
        add("mprt", str(f, 0x20)); add("fprt", str(f, 0x28)); add("mcht", str(f, 0x30)); add("fcht", str(f, 0x38)); add("data", hx(F<unsigned>(f, 0x40)));
    } else if (!strcmp(sig, "FLST") || !strcmp(sig, "OTFT")) add("ids", idarray(f, 0x20));
    else if (!strcmp(sig, "REVB")) { std::string v; for (int i = 0; i < 14; ++i) { char b[4]; snprintf(b, sizeof b, "%02x", F<unsigned char>(f, 0x28 + i)); v += b; } add("data", v); }
    else if (!strcmp(sig, "MATT")) {
        add("pnam", hx((unsigned)F<unsigned long long>(f, 0x20))); add("mnam", str(f, 0x28));
        add("cnam", fbits(f, 0x34) + "," + fbits(f, 0x38) + "," + fbits(f, 0x3c)); add("bnam", fbits(f, 0x40));
        add("fnam", hx(F<unsigned>(f, 0x44))); add("hnam", hx((unsigned)F<unsigned long long>(f, 0x48)));
    } else if (!strcmp(sig, "LTEX")) {
        add("tnam", hx((unsigned)F<unsigned long long>(f, 0x20))); add("hnam", hx(F<unsigned short>(f, 0x28)));
        add("mnam", hx((unsigned)F<unsigned long long>(f, 0x30))); add("snam", hx(F<unsigned char>(f, 0x38)));
        std::string g = "["; bool first = true;               // inline list: head item +0x40, next +0x48, nodes {item,next}
        unsigned long long item = F<unsigned long long>(f, 0x40); const char* next = F<const char*>(f, 0x48);
        if (item) { g += hx((unsigned)item); first = false; }
        while (next) { item = F<unsigned long long>(next, 0); if (item) { if (!first) g += ","; g += hx((unsigned)item); first = false; } next = F<const char*>(next, 8); }
        add("gnam", g + "]");
    } else if (!strcmp(sig, "ECZN")) {
        add("owner", hx((unsigned)F<unsigned long long>(f, 0x20))); add("loc", hx((unsigned)F<unsigned long long>(f, 0x28)));
        add("rank", std::to_string(F<signed char>(f, 0x30))); add("minlvl", std::to_string(F<signed char>(f, 0x31)));
        add("flags", hx(F<unsigned char>(f, 0x32))); add("maxlvl", std::to_string(F<signed char>(f, 0x33)));
    } else if (!strcmp(sig, "SOUN")) { obnd(); add("sdsc", hx((unsigned)F<unsigned long long>(f, 0x30))); }
    else if (!strcmp(sig, "ASPC")) {
        obnd(); add("snam", hx((unsigned)F<unsigned long long>(f, 0x30))); add("rdat", hx((unsigned)F<unsigned long long>(f, 0x38)));
        add("bnam", hx((unsigned)F<unsigned long long>(f, 0x40)));
    }
    return s;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: form_list <Data dir\\> <out.txt>\n"); return 2; }
    if (!g_TESForm_ctor_flag) {                                   // what the first TESForm ctor does
        for (int k = 0; k < 0x8a; ++k) memcpy(g_pszNONE + 24 * k + 8, *(const char**)(g_pszNONE + 24 * k), 4);
        g_TESForm_ctor_flag = 1;
    }
    void (*inits[])() = {sub_14001d160, sub_14001ef60, sub_140019810, sub_14001ea60, sub_14001f730, sub_14001ccb0,
                         sub_14001f4b0, sub_14001efe0, sub_14001ee70, sub_14001eaa0, sub_14001c550, sub_1400164c0,
                         sub_14001ccf0, sub_14001c5e0, sub_14001a430, sub_1400195a0, sub_14001e9e0, sub_14001c070};
    for (auto init : inits) init();
    sub_140ece070(0);                                       // BSResource::Initialize (engine startup; TESDataHandler ctor uses it)
    char* dh = g_TESDataHandler;                               // TESDataHandler in its static storage
    g_pTESDataHandler = sub_1401b6290(dh);
    dh[0xda8] = 1;                                          // "loading", as the engine's loader sets it

    char* f = (char*)sub_14010b9f0(0x4c8);
    sub_1401c9b20(f, argv[1], "Skyrim.esm", 0x800, 0, NULL);
    if (*(unsigned*)f) { fprintf(stderr, "TESFile ctor status %u\n", *(unsigned*)f); return 1; }
    sub_1401cc6c0(f, 0);
    if (!sub_1401ca460(f, 0, 0)) { fprintf(stderr, "OpenTES failed\n"); return 1; }

    std::vector<std::string> lines;
    unsigned loaded = 0, failed = 0;
    bool need_next = true;
    for (;;) {
        if (need_next && !sub_1401cd400(f, 1, 0)) break;
        need_next = true;
        unsigned sig = *(unsigned*)(f + 0x284);
        if (!memcmp(&sig, "GRUP", 4)) {
            unsigned label = *(unsigned*)(f + 0x28c);
            int gtype = *(int*)(f + 0x290);
            if (gtype == 0 && !starter(label)) {
                if (!sub_1401ccee0(f)) break;
                need_next = false;                          // SkipGroup leaves the next header current
            }
            continue;
        }
        if (!starter(sig)) continue;
        unsigned id = *(unsigned*)(f + 0x290);
        if (!sub_1401c1050(dh, f, 0, NULL, 0)) { ++failed; fprintf(stderr, "LoadForm failed %.4s %08x\n", (const char*)&sig, id); continue; }
        const char* form = (const char*)sub_1401e5860(id);
        if (!form) { ++failed; fprintf(stderr, "no form %08x after LoadForm\n", id); continue; }
        ++loaded;
        char head[64];
        char s4[5] = {0}; memcpy(s4, &sig, 4);
        snprintf(head, sizeof head, "%s %08x %08x", s4, F<unsigned>(form, 0x14), F<unsigned>(form, 0x10) & ~8u);
        lines.push_back(head + fields(form, s4));
    }
    sub_1401cac40(f, 1);
    FILE* out = fopen(argv[2], "w");
    for (auto& l : lines) fprintf(out, "%s\n", l.c_str());
    fclose(out);
    printf("loaded %u forms, %u failed\n", loaded, failed);
    return failed ? 1 : 0;
}
