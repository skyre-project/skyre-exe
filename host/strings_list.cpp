// strings_list.cpp -- runnable host #9: load a plugin's localized string tables (.STRINGS / .DLSTRINGS / .ILSTRINGS)
// with the engine's own loader and dump what it holds. Oracle: project-internal tooling
//.
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does:
//   * BSResource set-up as Main::Init / the archive registration do (scaffold/resource.h): Initialize, the "data" root,
//     "Skyrim - Interface.bsa" (where every vanilla string table is packed), the loose "data\" prefix;
//   * the plugin's TESFile as TESDataHandler builds it (scaffold/datahandler.h), then LoadFile's call for a localized
//     plugin: sub_14020dee0(file). The language is the engine's sLanguage:General setting (static data, "ENGLISH";
//     no INI is read here).
// What the engine keeps, and how the host reads it back:
//   * .STRINGS: sub_140210ea0 gives the table index of the file (get-or-load; on the second call a map hit) and has put
//     every string, as a BSFixedString, into the B-tree DAT_1421a3e88 keyed {index, id}. The host walks that tree's
//     leaves (node: u32 count at +0x3FC, top bit = leaf; leaf entries 0x10 {u32 index, u32 id, BSFixedString};
//     inner nodes: keys at +8*i, children at +0x1F0+8*i). The engine keeps no offsets for this kind.
//   * .DLSTRINGS / .ILSTRINGS: sub_1402102a0 returns the table object (map hit); its directory went into the B-tree
//     DAT_1421a3e90 keyed {object index (+0x30), id} -> offset (12-byte leaf entries); every string is fetched with the engine's reader
//     sub_140211980(table, id, &buffer, 0) (IL: from the cached blob; DL: read on demand from the open stream).
// Output (one line per string, sorted by kind then id):
//   <kind> <id %08x> <offset %x | -> <len> <fnv64 %016x> <first 60 bytes escaped>
// = strings_oracle.py's entry lines with the kind in front and, for .STRINGS, the offset replaced by "-".
// Usage (from the game folder): strings_list <Data dir\> <plugin file> <out.txt>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include "scaffold/common.h"
#include "scaffold/datahandler.h"
#include "scaffold/resource.h"
#include <string>
#include <vector>
#include "global_names.h"  // global names

extern "C" {
extern char* DAT_1421a3e88;           // .STRINGS tree {pool, root +8, .., count +0x18, levels +0x1c}
extern char* DAT_1421a3e90;           // DL/IL directory tree, same node layout
extern const char* DAT_142079520;     // ".STRINGS"
extern const char* DAT_142079528;     // ".DLSTRINGS"
extern const char* DAT_142079530;     // ".ILSTRINGS"
extern char DAT_142079548[];          // DL table map
extern char DAT_142079578[];          // IL table map
extern unsigned char DAT_1420795b0, DAT_1420795c8;   // DL / IL cache flags

long long sub_140eb1100(char** p);                   // BSFixedString release
unsigned sub_140210ea0(char** name, const char* ext);
char* sub_1402102a0(char* map, char** name, const char* ext, unsigned char cache);
void sub_140211980(char* table, unsigned id, char** buf, unsigned cap);   // text -> *buf (reallocated)
long long sub_140cddfd0(char** p);
}

using scaffold::F;

struct Entry { unsigned idx, id, off; const char* text; };
// stride: leaf entry size (0x10 for the .STRINGS tree, max 0x3e per leaf; 0xc for the DL/IL directory tree, max 0x54)
static void walk(const char* node, std::vector<Entry>& out, int depth, unsigned stride) {
    if (!node || depth > 8) return;
    unsigned c = F<unsigned>(node, 0x3fc);
    if (c & 0x80000000u) {
        c &= 0x7fffffffu;
        for (unsigned i = 0; i < c && i < (stride == 0x10 ? 0x3eu : 0x54u); ++i) {
            const char* e = node + stride * i;
            out.push_back(Entry{F<unsigned>(e, 0), F<unsigned>(e, 4), F<unsigned>(e, 8), F<const char*>(e, 8)});
        }
        return;
    }
    for (unsigned i = 0; i <= c && i < 0x3f; ++i) walk(F<const char*>(node, 0x1f0 + 8 * i), out, depth + 1, stride);
}

static std::string line(const char* kind, unsigned id, const char* off, const char* text, size_t n) {
    char b[160];
    snprintf(b, sizeof b, "%s %08x %s %zu %016llx ", kind, id, off, n, scaffold::fnv64(text, n));
    return b + scaffold::esc(text, n < 60 ? n : 60);
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: strings_list <Data dir\\> <plugin> <out.txt>\n"); return 2; }
    setvbuf(stderr, NULL, _IONBF, 0);
    scaffold::install_crash_reporter();
    scaffold::fill_sig_table();
    scaffold::init_resource();
    if (!scaffold::register_archive("Skyrim - Interface.bsa")) fprintf(stderr, "strings: no Skyrim - Interface.bsa\n");
    scaffold::add_loose_data();
    char* f = scaffold::open_plugin(argv[1], argv[2], 0);
    if (!f) return 1;
    if (!scaffold::plugin_localized(f)) fprintf(stderr, "strings: %s is not localized (LoadFile would not load tables)\n", argv[2]);
    sub_14020dee0(f);

    std::vector<std::string> lines;
    char* name = 0;
    sub_140eb0f90(&name, f + 0x58);   // BSFixedString ctor (declared in scaffold/resource.h)
    // .STRINGS
    unsigned sidx = sub_140210ea0(&name, pStringsFileExtC);
    std::vector<Entry> ents;
    if (PLInfoMap) walk(F<const char*>(PLInfoMap, 8), ents, 0, 0x10);
    size_t ns = 0;
    for (auto& e : ents)
        if (e.idx == sidx) {
            const char* t = e.text ? e.text : "";
            lines.push_back(line("strings", e.id, "-", t, strlen(t)));
            ++ns;
        }
    fprintf(stderr, "strings: .STRINGS index %u: %zu strings (tree holds %zu)\n", sidx, ns, ents.size());
    // .DLSTRINGS / .ILSTRINGS
    struct K { const char* kind; char* map; const char* ext; unsigned char cache; } kinds[2] = {
        {"dlstrings", g_TESFile_ReadLString_data, g_pszDLSTRINGS, bKeepDLStringBlocksLoaded_General}, {"ilstrings", g_TESFile_ReadLocalizedString_data, g_pszILSTRINGS, bKeepILStringBlocksLoaded_General}};
    std::vector<Entry> dir;
    if (g_RegisterGroupPairRecords_ptr_2) walk(F<const char*>(g_RegisterGroupPairRecords_ptr_2, 8), dir, 0, 0xc);
    for (auto& k : kinds) {
        char* t = sub_1402102a0(k.map, &name, k.ext, k.cache);
        if (!t) { fprintf(stderr, "strings: no %s table object\n", k.kind); continue; }
        unsigned tidx = F<unsigned>(t, 0x30);
        if (getenv("STRINGS_DEBUG"))
            fprintf(stderr, "strings: %s object %p: path=%s stream=%p dataStart=%u\n", k.kind, (void*)t,
                    F<const char*>(t, 0x28) ? F<const char*>(t, 0x28) : "(null)", F<void*>(t, 0x18), F<unsigned>(t, 0x14));
        size_t n = 0;
        for (auto& e : dir) {
            if (e.idx != tidx) continue;
            char* buf = 0;
            sub_140211980(t, e.id, &buf, 0);
            const char* s = buf ? buf : "";
            char off[16];
            snprintf(off, sizeof off, "%x", e.off);
            lines.push_back(line(k.kind, e.id, off, s, strlen(s)));
            sub_140cddfd0(&buf);
            ++n;
        }
        fprintf(stderr, "strings: %s index %u: header count %u, dataSize %u, %zu strings, cached=%d\n", k.kind, tidx,
                F<unsigned>(t, 0), F<unsigned>(t, 0x10), n, F<void*>(t, 8) != NULL);
    }
    sub_140eb1100(&name);
    FILE* out = fopen(argv[3], "w");
    if (!out) { fprintf(stderr, "cannot write %s\n", argv[3]); return 1; }
    for (auto& l : lines) fprintf(out, "%s\n", l.c_str());
    fclose(out);
    printf("strings: %s: %zu lines\n", argv[2], lines.size());
    return 0;
}
