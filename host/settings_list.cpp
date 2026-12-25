// settings_list.cpp -- runnable host #8: the engine's settings after start-up, built by the engine's own code, dumped.
// Oracle: project-internal tooling
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does:
//   * retail's static initialisers (scaffold/staticinit.h) -- they construct every Setting {vtbl, value, name} with its
//     compiled-in default and register it: INI settings in INISettingCollection (singleton sub_14019d780) or
//     INIPrefSettingCollection (sub_1401b5310) through SettingCollectionList::InsertSetting (vtbl[1], sub_140192240),
//     game settings in GameSettingCollection (sub_1401499e0, a case-insensitive name map) through its vtbl[1];
//   * the INI reads of Main::Init (sub_140652ab0): per collection, path -> collection+8, vtbl[5] OpenHandle,
//     vtbl[9] ReadSettings (sub_1401924c0 -> vtbl[4] ReadSetting sub_140fd0e10 per setting = Win32 profile API),
//     vtbl[6] CloseHandle, inside the TLS +0x768 tag 0x66 scope. Main::Init reads My Games\Skyrim.ini and
//     SkyrimCustom.ini into INISettingCollection and Skyrim.ini + SkyrimPrefs.ini into INIPrefSettingCollection; the
//     host reads one file per collection (args), so each dumped value has exactly one source file;
//   * GMST: the plugins in load order (Skyrim, Update, Dawnguard, HearthFires, Dragonborn) opened as
//     TESDataHandler::LoadFiles does (scaffold/datahandler.h), string tables of localized plugins loaded as LoadFile
//     does (sub_14020dee0, BSResource with "Skyrim - Interface.bsa" registered: scaffold/resource.h), then
//     LoadFile's walk restricted to the GMST group: LoadForm (sub_1401c1050) case 3 -> GameSettingCollection
//     vtbl[10] (sub_14024ecf0) finds the registered Setting by EDID and vtbl[4] (sub_14024ebc0) reads DATA.
// Output (sorted), one line per REGISTERED setting:
//   <ini basename> <key:Section> <type> <value>       INISettingCollection / INIPrefSettingCollection (name split
//                                                      by the engine: no ':' -> section MAIN)
//   GMST <name> <type> <value>                        GameSettingCollection
// type = Setting::GetType (sub_140fc25d0) by name; value printed as settings_oracle.py prints it.
// Usage (from the game folder): settings_list <Data dir\> <ini> <prefs ini> <out.txt>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include "scaffold/common.h"
#include "scaffold/staticinit.h"
#include "scaffold/datahandler.h"
#include "scaffold/resource.h"
#include <algorithm>
#include <string>
#include <vector>

extern "C" {
void* sub_14019d780();                // INISettingCollection::GetSingleton
void* sub_1401b5310();                // INIPrefSettingCollection::GetSingleton
void* sub_1401499e0();                // GameSettingCollection::GetSingleton
int sub_140fc25d0(const char* name);  // Setting::GetType
void sub_140fd11f0(const void* setting, char* out);   // INI section of a setting ("MAIN" when the name has no ':')
void sub_140fd1250(const void* setting, char* out);   // INI key of a setting
}

using scaffold::F;

static const char* const TYPE_NAMES[] = {"bool", "char", "uchar", "int", "uint", "float", "string", "rgb", "rgba", "unknown"};

static std::string value_text(const char* s, int type) {
    char b[64];
    switch (type) {
    case 0: snprintf(b, sizeof b, "%d", F<unsigned char>(s, 8) != 0); return b;
    case 1: snprintf(b, sizeof b, "%d", (int)F<signed char>(s, 8)); return b;
    case 3: snprintf(b, sizeof b, "%d", F<int>(s, 8)); return b;
    case 5: return scaffold::py_repr((double)F<float>(s, 8));
    case 6: {
        const char* v = F<const char*>(s, 8);
        return v ? scaffold::esc(v, strlen(v)) : std::string("<null>");
    }
    case 7: case 8: snprintf(b, sizeof b, "%08x", F<unsigned>(s, 8)); return b;
    default: snprintf(b, sizeof b, "%u", F<unsigned>(s, 8)); return b;     // uchar 'h', uint, unknown: dword
    }
}
// ini = true: the name as the INI reader uses it, "key:Section" from the engine's own split (sub_140fd1250 key,
// sub_140fd11f0 section); GMST: the registered name
static std::string line_of(const char* src, const char* s, bool ini) {
    const char* name = F<const char*>(s, 0x10);
    int t = sub_140fc25d0(name);
    std::string n = name ? name : "<null>";
    if (ini && name) {
        char key[64] = {0}, sec[64] = {0};
        sub_140fd1250(s, key);
        sub_140fd11f0(s, sec);
        n = std::string(key) + ":" + sec;
    }
    return std::string(src) + " " + n + " " + TYPE_NAMES[t >= 0 && t <= 9 ? t : 9] + " " + value_text(s, t);
}

// Main::Init's per-collection sequence
static bool read_collection(char* coll, const char* path) {
    unsigned tag = core1_tlsAllocTag;
    core1_tlsAllocTag = 0x66;
    if (strcmp(coll + 8, path)) strcpy_s(coll + 8, 0x104, path);
    typedef bool (*Open)(void*, int);
    typedef bool (*Act)(void*);
    void** vt = *(void***)coll;
    bool ok = ((Open)vt[5])(coll, 0);
    if (ok) {
        ((Act)vt[9])(coll);
        ((Act)vt[6])(coll);
    }
    core1_tlsAllocTag = tag;
    return ok;
}
static void dump_list(const char* coll, const char* src, std::vector<std::string>& lines) {
    // BSSimpleList<Setting*> at +0x118: {item, next}
    for (const char* n = coll + 0x118; n; n = F<const char*>(n, 8))
        if (const char* s = F<const char*>(n, 0)) lines.push_back(line_of(src, s, true));
}
static const char* base_name(const char* p) {
    const char* b = p;
    for (const char* q = p; *q; ++q) if (*q == '\\' || *q == '/') b = q + 1;
    return b;
}

int main(int argc, char** argv) {
    if (argc < 5) { fprintf(stderr, "usage: settings_list <Data dir\\> <ini> <prefs ini> <out.txt>\n"); return 2; }
    setvbuf(stderr, NULL, _IONBF, 0);
    scaffold::install_crash_reporter();
    scaffold::g_tag = "settings";
    scaffold::g_before_stub_exit = [] { if (hostcov::g_sites && hostcov::g_out) hostcov::dump(); };
    if (!scaffold::run_retail_initializers()) return 1;

    // ---- INI files
    char full[MAX_PATH], fullp[MAX_PATH];
    GetFullPathNameA(argv[2], MAX_PATH, full, NULL);
    GetFullPathNameA(argv[3], MAX_PATH, fullp, NULL);
    char* ini = (char*)sub_14019d780();
    char* pref = (char*)sub_1401b5310();
    bool ok1 = read_collection(ini, full), ok2 = read_collection(pref, fullp);
    std::vector<std::string> lines;
    dump_list(ini, base_name(full), lines);
    size_t n_ini = lines.size();
    dump_list(pref, base_name(fullp), lines);
    size_t n_pref = lines.size() - n_ini;
    fprintf(stderr, "settings: INISettingCollection %zu settings (open %d), INIPrefSettingCollection %zu (open %d)\n",
            n_ini, ok1, n_pref, ok2);

    // ---- GMST records
    if (!getenv("SETTINGS_NO_GMST")) {
        scaffold::fill_sig_table();
        scaffold::init_resource();
        scaffold::register_archive("Skyrim - Interface.bsa");
        char* dh = scaffold::make_data_handler();
        static const char* const PLUGINS[] = {"Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"};
        unsigned char idx = 0;
        for (const char* pn : PLUGINS) {
            char* f = scaffold::open_plugin(argv[1], pn, idx);
            if (!f) return 1;
            ++idx;
            if (!sub_1401ca460(f, 0, 0)) { fprintf(stderr, "%s: OpenTES failed\n", pn); return 1; }
            scaffold::load_plugin_strings(f);
            unsigned n = 0, bad = 0;
            bool need_next = true;
            for (;;) {
                if (need_next && !sub_1401cd400(f, 1, 0)) break;
                need_next = true;
                unsigned sig = F<unsigned>(f, 0x284);
                if (!memcmp(&sig, "GRUP", 4)) {
                    if (F<int>(f, 0x290) == 0 && memcmp(f + 0x28c, "GMST", 4)) {   // only the GMST top group
                        if (!sub_1401ccee0(f)) break;
                        need_next = false;
                    }
                    continue;
                }
                if (memcmp(&sig, "GMST", 4)) continue;
                if (sub_1401c1050(dh, f, 0, NULL, 0)) ++n; else ++bad;
            }
            sub_1401cac40(f, 1);
            fprintf(stderr, "settings: %s: %u GMST records loaded, %u not\n", pn, n, bad);
        }
        // GameSettingCollection map: NiTMapBase at +0x118 {vtbl, u32 capacity +0x120, buckets +0x128, count +0x130},
        // items {next, key, Setting*}
        char* gs = (char*)sub_1401499e0();
        unsigned cap = F<unsigned>(gs, 0x120);
        char** buckets = F<char**>(gs, 0x128);
        size_t ng = 0;
        for (unsigned i = 0; i < cap && buckets; ++i)
            for (char* it = buckets[i]; it; it = F<char*>(it, 0))
                if (const char* s = F<const char*>(it, 0x10)) { lines.push_back(line_of("GMST", s, false)); ++ng; }
        fprintf(stderr, "settings: GameSettingCollection %zu settings (map count %u)\n", ng, F<unsigned>(gs, 0x130));
    }

    std::sort(lines.begin(), lines.end());
    FILE* out = fopen(argv[4], "w");
    if (!out) { fprintf(stderr, "cannot write %s\n", argv[4]); return 1; }
    for (auto& l : lines) fprintf(out, "%s\n", l.c_str());
    fclose(out);
    printf("settings: %zu lines\n", lines.size());
    fflush(stdout);
    if (hostcov::g_sites && hostcov::g_out) hostcov::dump();
    _exit(0);   // static destructors of a half-started engine are not part of this check
}
