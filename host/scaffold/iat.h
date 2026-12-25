// scaffold/iat.h -- redirect one of OUR image's import slots (IAT) to a host function. Scaffolding, NOT game code:
// used to observe or replace an OS call the engine makes (boot: CreateWindowExA milestone, SetUnhandledExceptionFilter).
// Moved here from boot.cpp.
#pragma once
#include <windows.h>
#include <string.h>

namespace scaffold {
static void** iat_slot(const char* dll, const char* fn) {
    char* base = (char*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress) return NULL;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); d->Name; ++d) {
        if (_stricmp(base + d->Name, dll)) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (!strcmp((const char*)ibn->Name, fn)) return (void**)&slots->u1.Function;
        }
    }
    return NULL;
}
static bool redirect(const char* dll, const char* fn, void* to) {
    void** s = iat_slot(dll, fn);
    if (!s) return false;
    DWORD old;
    VirtualProtect(s, sizeof(void*), PAGE_READWRITE, &old);
    *s = to;
    VirtualProtect(s, sizeof(void*), old, &old);
    return true;
}
}  // namespace scaffold
