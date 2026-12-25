// cell_list.cpp -- runnable host #6: load an interior CELL of Skyrim.esm with the engine's own code (base forms,
// TESObjectCELL, its references as real TESObjectREFR objects attached to the cell) without 3D, and dump it.
// Oracle: project-internal tooling
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does (project-internal tooling
// 01-cell-load-scope.md, section 3):
//   * signature-table fill, the factory static initialisers of the base types, BSResource::Initialize,
//     the TESDataHandler singleton, a zeroed save-load manager and ProcessLists stand-in (the engine's are
//     only read for "loading a save" / lock state on this path),
//   * phase 1 = TESDataHandler::LoadFile's walk for a master: enter the needed base-type groups and the CELL
//     group (GRUP types 2/3/6, and 8 of the target cell only), skip the rest and the temporary children (type 9),
//     LoadForm per base/CELL/REFR record -- every interior cell and the target's persistent references exist
//     afterwards, with TLS +0x5d8 ("loading, do not attach 3D") set as LoadFiles sets it,
//   * further engine state the path reads (see scaffold::install and main): Papyrus VM + task manager stand-ins
//     (VMAD data is dropped), the BSPointerHandle table init of the engine's startup, the "PathingCell" creator
//     static initialiser, a TES stand-in (NavMeshInfoMap) and an empty pathing-space manager for the cell's NAVM,
//   * phase 2 = the cell's temporary references: LoadCellChildren (sub_1402c5490) on the cell's record.
// Usage: cell_list <absolute Data dir with trailing \> <cell formID hex> <out.txt>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include <string>
#include <vector>
#include <algorithm>
#include "global_names.h"  // global names

extern "C" {
extern char DAT_142078218[];
extern unsigned char DAT_1421a3c74;
extern char DAT_1421a2890[];          // TESDataHandler static storage
extern void* DAT_14219ded8;           // TESDataHandler*
extern void* DAT_143223e18;           // save-load manager
extern void* DAT_14219e570;           // ProcessLists
extern "C" __declspec(thread) unsigned char bsa2_tlsFlag5d8;   // TLS +0x5d8 "loading" (retail-shaped TLS block)
void* sub_14010b9f0(unsigned long long size);
void* sub_1401c9b20(void* self, const char* dir, const char* name, unsigned bufSize, int mode, void* parent);
void sub_1401cc6c0(void* self, unsigned char compileIndex);
bool sub_1401ca460(void* self, int mode, int forceWrite);
bool sub_1401cd400(void* self, int skipIgnored, int noSubrecords);
bool sub_1401ccee0(void* self);
void sub_1401cac40(void* self, int flag);
char* sub_1401b6290(char* self);
void sub_1401bdb30(void* dh, void* file);                              // TESDataHandler::AddFile
char sub_1401c1050(void* dh, void* file, char a3, void* existing, char a5);
void* sub_1401e5860(unsigned formID);
char sub_140ece070(unsigned char);
bool sub_1401ccd50(void* file, void* cell);                            // seek the file to the cell's record
bool sub_1402c5490(void* cell, void* file);                            // LoadCellChildren
void sub_140018430(); void sub_140018520(); void sub_1400175b0(); void sub_140016c50();   // DOOR STAT LIGH FURN
void sub_140088700();                 // static initialiser: "PathingCell" creator -> pathing factory manager
extern void* DAT_1421a36e0;           // Papyrus VM singleton (read by the VMAD loader sub_1401e6640)
extern char DAT_142078f28;            // "queue script loads as tasks" switch (sub_1401e6640)
extern void* DAT_14331f570;           // task manager (BSVMLoadTask queue, vtbl slot 0x11)
extern void* DAT_1432303b8;           // TES singleton (NavMesh::Load asks it for the NavMeshInfoMap, +0x2b0)
extern unsigned DAT_1421a426c, DAT_1421a4270;   // BSPointerHandle free-list head / tail
extern unsigned DAT_1421a4280[];       // BSPointerHandle table: 0x100000 entries x 16 B
extern void* DAT_1431df208;           // pathing-space manager (NavMeshInfo::Init resolves the parent space through it)
}

// ---- scaffolding: Papyrus VM / task-manager stand-ins (NOT game code). A scripted form's VMAD subrecord goes to
// sub_1401e6640, which needs the VM singleton and, in the loading state (DAT_142078f28 && TESDataHandler+0xda8),
// queues a BSVMLoadTask on the task manager. The oracle does not cover scripts, so the stand-ins only answer the
// calls that function makes and the task manager drops the task (script data is skipped).
namespace scaffold {
static void* noop_ret0(void*) { return nullptr; }
static void noop_dtor(void*, int) {}
static void* vm_bind_policy(void*, unsigned, void*) { return nullptr; }          // slot 0x20 of the 0x168 result
static void* vm_policy_vt[8] = {(void*)noop_dtor, 0, 0, 0, (void*)vm_bind_policy, 0, 0, 0};
struct Obj { void** vt; long rc; long pad; };
static Obj vm_policy = {vm_policy_vt, 1, 0};
static void* vm_get_policy(void*) { return &vm_policy; }                          // slot 0x168
static void* vm_handle_vt[0x40];                                                    // slot 0 dtor, 0x168, 0x178
static Obj vm_handle = {vm_handle_vt, 1, 0};                                        // refcount never drops to 0
static char vm[0x400];                                                              // +0x210 = vm_handle
static void taskmgr_drop(void*, void*) {}                                           // slot 0x11: drop the task
static void* taskmgr_vt[0x20];
static Obj taskmgr = {taskmgr_vt, 0, 0};
static void install(char* dh) {
    for (auto& e : vm_handle_vt) e = (void*)noop_ret0;
    vm_handle_vt[0] = (void*)noop_dtor;
    vm_handle_vt[0x168 / 8] = (void*)vm_get_policy;
    *(Obj**)(vm + 0x210) = &vm_handle;
    GameVM_pInstance = vm;
    for (auto& e : taskmgr_vt) e = (void*)noop_ret0;
    taskmgr_vt[0x11] = (void*)taskmgr_drop;
    pIOManager = &taskmgr;
    bBackgroundLoadVMData_General = 1;                                      // loading state: queue (= drop) script loads
    dh[0xda8] = 1;                                          // TESDataHandler "loading", as the engine's loader sets it
}
}

static const char* const BASE[] = {"DOOR", "STAT", "LIGH", "FURN"};
static bool wanted_top(unsigned label) {
    if (!memcmp(&label, "CELL", 4)) return true;
    for (const char* s : BASE) if (!memcmp(&label, s, 4)) return true;
    return false;
}
template <class T> static T F(const void* p, size_t off) { T v; memcpy(&v, (const char*)p + off, sizeof v); return v; }

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: cell_list <Data dir\\> <cell formID hex> <out.txt>\n"); return 2; }
    unsigned cellId = (unsigned)strtoul(argv[2], NULL, 16);
    if (!g_TESForm_ctor_flag) {
        for (int k = 0; k < 0x8a; ++k) memcpy(g_pszNONE + 24 * k + 8, *(const char**)(g_pszNONE + 24 * k), 4);
        g_TESForm_ctor_flag = 1;
    }
    sub_140018430(); sub_140018520(); sub_1400175b0(); sub_140016c50();
    sub_140088700();                                         // as the CRT would (NVNM navmesh data names its parent by it)
    sub_140ece070(0);
    char* dh = g_TESDataHandler;
    g_pTESDataHandler = sub_1401b6290(dh);
    pSaveLoadGame = calloc(1, 0x348);                        // "not loading a save", no changed forms
    // scaffolding: the manager's change-flags buffer (+0x330: spin lock @+0x30, u32->flags hash map @+8), empty;
    // TESForm::AddChange (sub_1401e5650 -> sub_140616ce0) records into it while references load
    *(void**)((char*)pSaveLoadGame + 0x330) = calloc(1, 0x100);
    ProcessLists_pInstance = calloc(1, 0x1000);                       // ProcessLists stand-in (its locks are free)
    scaffold::install(dh);
    // BSPointerHandle table, as the engine's startup (sub_140652ab0) initialises it inline: every entry's index
    // field links to the next (the last to itself), free list head 0 / tail 0xFFFFF. References get their handle here.
    g_BSPointerHandleManager_GetHandle_int = 0;
    memset(BSPointerHandleManager_5_HandleEntries, 0, 0x100000 * 16);
    for (unsigned i = 0; i < 0x100000; ++i)
        BSPointerHandleManager_5_HandleEntries[4 * i] = (BSPointerHandleManager_5_HandleEntries[4 * i] & 0xFFF00000u) | ((i + 1 < 0x100000 ? i + 1 : i) & 0xFFFFF);
    g_BSPointerHandleManager_GetHandle_int_2 = 0xFFFFF;
    g_tes = calloc(1, 0x400);                        // TES stand-in: only its lazily built NavMeshInfoMap (+0x2b0) is used
    Pathing_pInstance = calloc(1, 0x100);                        // pathing-space manager stand-in: empty cache (+0x98 table, +0xa0 MRU array), free lock (+0x68)

    char* f = (char*)sub_14010b9f0(0x4c8);
    sub_1401c9b20(f, argv[1], "Skyrim.esm", 0x800, 0, NULL);
    if (*(unsigned*)f) { fprintf(stderr, "TESFile ctor status %u\n", *(unsigned*)f); return 1; }
    sub_1401cc6c0(f, 0);
    if (!sub_1401ca460(f, 0, 0)) { fprintf(stderr, "OpenTES failed\n"); return 1; }
    sub_1401bdb30(dh, f);

    // ---- phase 1: base forms + cells (+ persistent refs)
    bsa2_tlsFlag5d8 = 1;
    unsigned loaded = 0, failed = 0;
    bool need_next = true;
    for (;;) {
        if (need_next && !sub_1401cd400(f, 1, 0)) break;
        need_next = true;
        unsigned sig = *(unsigned*)(f + 0x284);
        if (!memcmp(&sig, "GRUP", 4)) {
            unsigned label = *(unsigned*)(f + 0x28c);
            int gtype = *(int*)(f + 0x290);
            bool skip = (gtype == 0) ? !wanted_top(label) : (gtype == 9 || gtype == 4 || gtype == 5 || gtype == 7);
            if (gtype == 8 && label != cellId) skip = true;   // only the target cell's persistent refs (the dump's scope)
            if (skip) { if (!sub_1401ccee0(f)) break; need_next = false; }
            continue;
        }
        if (!memcmp(&sig, "TES4", 4)) continue;
        // only the record types the dump covers: the base types, CELL and REFR. Persistent ACHR/PGRE/PHZD/... of
        // other cells are skipped (their bases -- NPC_, projectiles, hazards -- are not loaded, so the engine would
        // build e.g. a whole Character only to drop it)
        if (!wanted_top(sig) && memcmp(&sig, "REFR", 4)) continue;
        if (sub_1401c1050(dh, f, 0, NULL, 0)) ++loaded; else ++failed;
    }
    fprintf(stderr, "phase 1: %u records loaded, %u not\n", loaded, failed);

    // ---- phase 2: the cell's temporary references
    char* cell = (char*)sub_1401e5860(cellId);
    if (!cell) { fprintf(stderr, "cell %08x not loaded\n", cellId); return 1; }
    if (!sub_1401ccd50(f, cell)) { fprintf(stderr, "cannot locate cell record\n"); return 1; }
    bool ok = sub_1402c5490(cell, f);
    bsa2_tlsFlag5d8 = 0;

    // ---- dump
    std::vector<std::string> lines;
    char buf[512];
    snprintf(buf, sizeof buf, "CELL %08x flags=%08x cflags=%04x", F<unsigned>(cell, 0x14), F<unsigned>(cell, 0x10) & ~9u,
             F<unsigned short>(cell, 0x40) & ~0x40);
    lines.push_back(buf);
    unsigned cap = F<unsigned>(cell, 0x94);
    const char* ent = F<const char*>(cell, 0xb0);
    for (unsigned i = 0; i < cap && ent; ++i, ent += 0x10) {
        if (!F<void*>(ent, 8)) continue;                     // live entries have a non-null next
        const char* r = F<const char*>(ent, 0);
        const char* base = F<const char*>(r, 0x40);
        snprintf(buf, sizeof buf, "REF %08x type=%02x flags=%08x base=%08x btype=%02x pos=%08x,%08x,%08x rot=%08x,%08x,%08x scale=%u",
                 F<unsigned>(r, 0x14), F<unsigned char>(r, 0x1a), F<unsigned>(r, 0x10) & ~0x200009u,
                 base ? F<unsigned>(base, 0x14) : 0, base ? F<unsigned char>(base, 0x1a) : 0,
                 F<unsigned>(r, 0x54), F<unsigned>(r, 0x58), F<unsigned>(r, 0x5c),
                 F<unsigned>(r, 0x48), F<unsigned>(r, 0x4c), F<unsigned>(r, 0x50), F<unsigned short>(r, 0x98));
        lines.push_back(buf);
    }
    std::sort(lines.begin() + 1, lines.end());
    FILE* out = fopen(argv[3], "w");
    for (auto& l : lines) fprintf(out, "%s\n", l.c_str());
    fclose(out);
    sub_1401cac40(f, 1);
    printf("cell %08x: LoadCellChildren=%d, %zu refs\n", cellId, ok ? 1 : 0, lines.size() - 1);
    return ok ? 0 : 1;
}
