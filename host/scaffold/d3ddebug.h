// d3ddebug.h -- BOOT_D3DDEBUG=1: create the game's D3D11 device with the DEBUG layer and print what it reports (OUR
// scaffolding, GPL-3.0-or-later). The layer validates every call (out-of-range index/vertex buffers, unbound or mismatched
// shader resources, invalid state, leaks) -- the IASetIndexBuffer offset bug of 2026-11-07 would have been its first
// message. It needs d3d11_3SDKLayers.dll, which Windows installs with the optional feature "Graphics Tools"
// (Settings > System > Optional features); without it device creation with the flag fails, and this falls back to the
// normal device and says so. Messages are polled from the device's ID3D11InfoQueue by a small thread: each distinct
// message ID is printed the first BOOT_D3DDEBUG_REPEAT (default 3) times, with a per-ID count every 10 s.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>

namespace d3ddebug {
typedef HRESULT(WINAPI* Create_t)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                  const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
                                  ID3D11DeviceContext**);
static Create_t g_next;
static ID3D11InfoQueue* g_q;
static int g_repeat = 3;

static DWORD WINAPI poll(void*) {
    std::map<int, unsigned> seen;
    DWORD last_summary = GetTickCount();
    for (;;) {
        Sleep(200);
        UINT64 n = g_q->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0;
            if (FAILED(g_q->GetMessage(i, nullptr, &len)) || !len) continue;
            D3D11_MESSAGE* m = (D3D11_MESSAGE*)malloc(len);
            if (m && SUCCEEDED(g_q->GetMessage(i, m, &len))) {
                unsigned k = ++seen[m->ID];
                if (k <= (unsigned)g_repeat) {
                    static const char* sev[] = {"CORRUPTION", "ERROR", "WARNING", "INFO", "MESSAGE"};
                    fprintf(stderr, "boot: d3d11 %s #%d: %.*s\n", m->Severity <= 4 ? sev[m->Severity] : "?", (int)m->ID,
                            (int)m->DescriptionByteLength, m->pDescription);
                    fflush(stderr);
                }
            }
            free(m);
        }
        g_q->ClearStoredMessages();
        if (GetTickCount() - last_summary > 10000 && !seen.empty()) {
            last_summary = GetTickCount();
            fprintf(stderr, "boot: d3d11 debug: %zu distinct messages so far:", seen.size());
            int shown = 0;
            for (auto& kv : seen)
                if (shown++ < 12) fprintf(stderr, " #%d x%u", kv.first, kv.second);
            fprintf(stderr, "\n");
            fflush(stderr);
        }
    }
}
static HRESULT WINAPI create(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fl, UINT nfl,
                             UINT sdk, const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev,
                             D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_next(a, t, sw, flags | D3D11_CREATE_DEVICE_DEBUG, fl, nfl, sdk, sd, sc, dev, got, ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "boot: d3d11 debug layer NOT available (hr %08lx) -- install Windows' optional feature \"Graphics "
                        "Tools\"; continuing with the normal device\n", (unsigned long)hr);
        return g_next(a, t, sw, flags, fl, nfl, sdk, sd, sc, dev, got, ctx);
    }
    if (dev && *dev && SUCCEEDED((*dev)->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&g_q)) && g_q) {
        g_q->SetMuteDebugOutput(TRUE);           // ours prints them; the debugger output would duplicate them
        // never break: with no debugger attached a break-on-corruption/error is a debug break that ends the process
        // (it did, silently, ~10 s into the main menu)
        g_q->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_CORRUPTION, FALSE);
        g_q->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_ERROR, FALSE);
        g_q->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_WARNING, FALSE);
        g_q->SetMessageCountLimit(4096);
        CreateThread(nullptr, 0, poll, nullptr, 0, nullptr);
        fprintf(stderr, "boot: d3d11 debug layer on\n");
    }
    return hr;
}
// patch(hook): point the exe's d3d11!D3D11CreateDeviceAndSwapChain import at hook, return the previous target
typedef void* (*Patch_t)(void* hook);
static void install(Patch_t patch) {
    if (const char* r = getenv("BOOT_D3DDEBUG_REPEAT")) g_repeat = atoi(r);
    g_next = (Create_t)patch((void*)create);
    if (!g_next) fprintf(stderr, "boot: d3d11 debug: D3D11CreateDeviceAndSwapChain not imported\n");
}
}  // namespace d3ddebug
