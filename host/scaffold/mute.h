// mute.h -- silence Skyrim SE without skipping its audio path (OUR scaffolding, GPL-3.0-or-later). Shared by the boot
// host (BOOT_MUTE=1) and the retail capture proxy (capture.ini `mute = 1`).
//
// Skyrim SE creates XAudio2 2.7 through CoCreateInstance(CLSID_XAudio2); the redirect hooks that engine's
// CreateMasteringVoice (IXAudio2 slot 10) and forces the mastering voice's volume to 0, also against the game's own
// later SetVolume calls (voice vtable slot 12). Not done through the Windows per-app volume: Windows remembers that per
// executable, so visible runs would stay muted.
//
//   mute::install(redirect, log)   redirect(dll, fn, hook) points the exe's import slot at hook (true if imported)
#pragma once
#include <windows.h>
#include <objbase.h>   // LPUNKNOWN / IsEqualGUID under WIN32_LEAN_AND_MEAN (the capture proxy)
#include "reccap.h"   // REC_AUDIO=1: the sound recorder's XAPO on the mastering voice (it mutes instead of the volume)

namespace mute {
typedef HRESULT(WINAPI* CoCreateInstance_t)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
typedef HRESULT(WINAPI* SetVolume_t)(void*, float, UINT32);
typedef HRESULT(WINAPI* CreateMastering_t)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*);
typedef bool (*Redirect_t)(const char* dll, const char* fn, void* hook);
typedef void (*Log_t)(const char* msg);
static const GUID CLSID_XAudio2_7 = {0x5a508685, 0xa254, 0x4fba, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}};
static const GUID CLSID_XAudio2_7_Debug = {0xdb05ea35, 0x0329, 0x4d4b, {0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52}};
static SetVolume_t g_set_volume;
static CreateMastering_t g_create_mastering;
static Log_t g_log;
static void patch_slot(void** vtbl, int slot, void* to, void** orig) {
    DWORD old;
    VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &old);
    if (orig && !*orig) *orig = vtbl[slot];
    vtbl[slot] = to;
    VirtualProtect(&vtbl[slot], sizeof(void*), old, &old);
}
static HRESULT WINAPI set_volume(void* voice, float v, UINT32 op) {
    return g_set_volume(voice, reccap::tap_mutes() ? v : 0.0f, op);   // with the recorder's tap: the game's volume
}
static HRESULT WINAPI create_mastering(void* xa, void** voice, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 dev,
                                       const void* chain) {
    HRESULT hr = g_create_mastering(xa, voice, ch, rate, flags, dev, chain);
    if (SUCCEEDED(hr) && voice && *voice) {
        reccap::set_log(g_log);
        bool tap = reccap::attach_mastering(*voice);   // REC_AUDIO=1 only; the tap zeroes the mix after copying it
        patch_slot(*(void***)*voice, 12, (void*)set_volume, (void**)&g_set_volume);
        if (!tap) g_set_volume(*voice, 0.0f, 0);
        if (g_log) g_log(tap ? "mute: by the recorder's tap (scaffold/reccap.h)" : "mute: XAudio2 mastering voice at volume 0");
    }
    return hr;
}
static HRESULT WINAPI co_create_instance(REFCLSID cls, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* out) {
    static CoCreateInstance_t real =
        (CoCreateInstance_t)GetProcAddress(GetModuleHandleA("ole32.dll"), "CoCreateInstance");
    HRESULT hr = real(cls, outer, ctx, iid, out);
    if (SUCCEEDED(hr) && out && *out && (IsEqualGUID(cls, CLSID_XAudio2_7) || IsEqualGUID(cls, CLSID_XAudio2_7_Debug)))
        patch_slot(*(void***)*out, 10, (void*)create_mastering, (void**)&g_create_mastering);
    return hr;
}
static void install(Redirect_t redirect, Log_t log) {
    g_log = log;
    if (!redirect("ole32.dll", "CoCreateInstance", (void*)co_create_instance) && log)
        log("mute: CoCreateInstance not imported -- audio stays on");
}
}  // namespace mute
