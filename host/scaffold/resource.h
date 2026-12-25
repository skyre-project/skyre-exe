// scaffold/resource.h -- BSResource set-up the engine's start-up does before anything opens game files.
// Scaffolding, NOT game code; mirrors Main::Init (sub_140652ab0) + the archive registration of sub_14065de40:
//   * init_resource(): BSResource::Initialize sub_140ece070(0), then sub_140ece650("data") as Main::Init does;
//   * add_loose_data(): the loose "data\" prefix sub_14065de40 registers last (sub_140ecf7d0("data\\","data\\",0));
//   * register_archive(name): sub_140ecf2e0(name, LooseFileLocation("data\\"), listener=NULL), as the archive list
//     walk (sResourceArchiveList / sub_140ecf540) does per archive; a LooseFileLocation (vtbl_1417ff6e0, BSFixedString
//     path at +0x10) is built in static storage as the engine builds it on the stack.
// Hosts run from the game folder (cwd) so "data\..." resolves as for the real exe.
#pragma once
#include <stdio.h>
#include <string>
#include <windows.h>

extern "C" {
extern char vtbl_1417ff6e0[];                          // BSResource::LooseFileLocation vftable
void sub_140eb0f90(void* fixedString, const char* s);  // BSFixedString ctor
void sub_140ecf2e0(const char* archive, void* location, void* listener);   // register an archive
char sub_140ece070(unsigned char a1);                  // BSResource::Initialize
long long sub_140ece650(const char* root);             // set the resource root ("data")
void* sub_140ecf7d0(const char* prefix, const char* path, void* a3);       // RegisterPrefix (loose files)
}

namespace scaffold {
static char g_data_location[0x40];
static void init_resource() {
    sub_140ece070(0);
    sub_140ece650("data");
    *(void**)g_data_location = vtbl_1417ff6e0;
    sub_140eb0f90(g_data_location + 0x10, "data\\");
}
static void add_loose_data() { sub_140ecf7d0("data\\", "data\\", NULL); }
static bool register_archive(const char* name) {
    std::string p = std::string("data\\") + name;
    if (GetFileAttributesA(p.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    sub_140ecf2e0(name, g_data_location, NULL);
    return true;
}
}  // namespace scaffold
