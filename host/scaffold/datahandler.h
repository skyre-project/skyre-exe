// scaffold/datahandler.h -- plugin-loading prerequisites the engine's start-up / TESDataHandler::LoadFiles provide.
// Scaffolding, NOT game code; each piece names the engine code it stands in for:
//   * fill_sig_table(): the record-signature table's sig column (DAT_142078218, 0x8A x 24 B {name, sig, ...}), which
//     the first TESForm constructor (0x1401e3020) fills lazily (guard DAT_1421a3c74);
//   * make_data_handler(): the TESDataHandler singleton in its static storage (ctor sub_1401b6290) with the
//     "loading" byte +0xDA8 LoadFiles (sub_1401bec90) sets;
//   * open_plugin(): a 0x4C8 TESFile from the MemoryManager, ctor sub_1401c9b20(dir, name, 0x800, read) and the
//     compile index sub_1401cc6c0, as TESDataHandler::AddFile/LoadFiles do; masters are resolved by load order;
//   * load_plugin_strings(): what LoadFile (sub_1401c0c70) does for a localized plugin (TES4 flag 0x80 at +0x438):
//     the string tables of the plugin, sub_14020dee0 (needs BSResource, scaffold/resource.h).
// From esm_list.cpp / form_list.cpp / cell_list.cpp (which still carry their own copies).
#pragma once
#include <stdio.h>
#include <string.h>

extern "C" {
extern char DAT_142078218[];          // record-signature table
extern unsigned char DAT_1421a3c74;   // "sig column filled" guard
extern char DAT_1421a2890[];          // TESDataHandler static storage
extern void* DAT_14219ded8;           // TESDataHandler*
void* sub_14010b9f0(unsigned long long size);                                   // MemoryManager alloc
void* sub_1401c9b20(void* self, const char* dir, const char* name, unsigned bufSize, int mode, void* parent);
void sub_1401cc6c0(void* self, unsigned char compileIndex);
bool sub_1401ca460(void* self, int mode, int forceWrite);                       // OpenTES
bool sub_1401cd400(void* self, int skipIgnored, int noSubrecords);              // NextForm
bool sub_1401ccee0(void* self);                                                 // SkipGroup
void sub_1401cac40(void* self, int flag);                                       // Close
char* sub_1401b6290(char* self);                                                // TESDataHandler ctor
char sub_1401c1050(void* dh, void* file, char a3, void* existing, char a5);     // TESDataHandler::LoadForm
void sub_14020dee0(void* file);                                                 // load the plugin's string tables
}

namespace scaffold {
static void fill_sig_table() {
    if (DAT_1421a3c74) return;
    for (int k = 0; k < 0x8a; ++k) memcpy(DAT_142078218 + 24 * k + 8, *(const char**)(DAT_142078218 + 24 * k), 4);
    DAT_1421a3c74 = 1;
}
static char* make_data_handler() {
    char* dh = DAT_1421a2890;
    DAT_14219ded8 = sub_1401b6290(dh);
    dh[0xda8] = 1;
    return dh;
}
// 0 on failure (message printed)
static char* open_plugin(const char* dataDir, const char* name, unsigned char compileIndex) {
    char* f = (char*)sub_14010b9f0(0x4c8);
    sub_1401c9b20(f, dataDir, name, 0x800, 0, NULL);
    if (*(unsigned*)f) { fprintf(stderr, "%s: TESFile ctor status %u\n", name, *(unsigned*)f); return 0; }
    sub_1401cc6c0(f, compileIndex);
    return f;
}
static bool plugin_localized(const char* f) { return (*(const unsigned*)(f + 0x438) & 0x80) != 0; }
static void load_plugin_strings(char* f) { if (plugin_localized(f)) sub_14020dee0(f); }
}  // namespace scaffold
