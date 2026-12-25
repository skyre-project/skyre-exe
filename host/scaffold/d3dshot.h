// d3dshot.h -- D3D11 back-buffer screenshots (PNG) at chosen moments, to compare what our boot host renders with what
// retail renders (scaffolding, NOT game code; our own code, GPL-3.0-or-later). Shared unchanged by the boot host
// (src/host/boot.cpp, env BOOT_SHOT) and the retail capture proxy (tools/capture/src/capture.cpp, ini `shot`).
//
// Why not GDI: GetDC + BitBlt of the game window (BOOT_PEEK) reads all black -- runs on a private desktop
// (tools/capture/deskrun.py) get no DWM composition, and GDI does not see a DXGI swap chain's buffers anyway. Here the
// frame is read where it is made: in IDXGISwapChain::Present, BEFORE the real Present, the back buffer (GetBuffer(0))
// is copied (ResolveSubresource first when multisampled) into a STAGING texture, mapped, converted to 8-bit RGB and
// written as a dependency-free PNG (zlib stream of stored deflate blocks). Formats: R8G8B8A8 (UNORM/SRGB/TYPELESS),
// B8G8R8A8 / B8G8R8X8 (all three), R10G10B10A2, R16G16B16A16_FLOAT (clamped linear); anything else is logged and skipped.
// One log line per shot: "shot: <path> <w>x<h> fmt=<n> frame=<n> t=+<s> nonblack=<fraction> mean=(r,g,b) ...".
//
// The Present hook. When d3dtrace.h is active (BOOT_D3DTRACE / proxy `d3dtrace`) it owns the swap chain's Present slot
// and calls on_present() from its own hook. Otherwise hook_present() points the main module's
// d3d11!D3D11CreateDeviceAndSwapChain import at a wrapper (chaining to what the slot held) that patches the swap
// chain's Present vtable slot. A watcher thread re-takes the slot when an overlay (Steam's GameOverlayRenderer64 in
// retail) replaces it, chaining to the newcomer; a re-entry guard sends a nested call straight to the real Present.
//
// Timing. add_timed() queues shots at <anchor> + t seconds; anchor() (once; the integrator decides what the anchor
// is: WinMain entry, main menu settled, coc issued, in game) schedules them. request() takes a shot at the next Present
// (the input script's `shot <name>`). start_ingame_watch() fires anchor() once the player is in a cell with 3D loaded
// and no menu pauses the game (UI numPausesGame == 0) for 2 s -- the same test as the input script's wait_ingame.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "reccap.h"   // the input script's `rec`: frames read in on_present()

namespace d3dshot {

typedef void (*LogFn)(const char* line);   // one line, no newline
typedef void* (*PtrFn)();

static LogFn g_log_fn;
static bool g_trace_owns;   // set by d3dtrace::install: its Present hook calls on_present()
static ULONGLONG g_t0;      // set_log() time: the "t=+s" of the log lines

static void say(const char* fmt, ...) {
    char b[1024];
    int n = _snprintf_s(b, _TRUNCATE, "shot: ");
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(b + n, sizeof b - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (g_log_fn) {
        g_log_fn(b);
    } else {
        fprintf(stderr, "%s\n", b);
        fflush(stderr);
    }
}
static void set_log(LogFn fn) {
    g_log_fn = fn;
    if (!g_t0) g_t0 = GetTickCount64();
    reccap::set_log(fn);
}

// ---- the shot queue --------------------------------------------------------------------------------------------
enum { WAIT_ANCHOR = 0, DUE = 1, DONE = 2 };
struct Shot { char path[MAX_PATH]; double rel; ULONGLONG due; int state; };
static Shot g_shots[64];
static int g_nshots;
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile LONG g_ndue;                         // shots in state DUE: the per-Present fast path
static volatile ULONGLONG g_next_due = ~0ull;        // earliest due tick of those
static volatile LONG g_anchored;
static volatile LONG g_frame;                        // Presents seen
static volatile LONG g_detail_req;                   // a shot named d3d_* was requested: d3dtrace makes the next
                                                     // frame a detail frame (d3dtrace.h h_Present)

static bool has_ext(const char* p) {
    const char* dot = strrchr(p, '.');
    const char* sl = strrchr(p, '\\');
    const char* sl2 = strrchr(p, '/');
    if (sl2 > sl) sl = sl2;
    return dot && (!sl || dot > sl);
}
// name -> full path: absolute names stay, others go under dir (may be empty: as given); ".png" appended when the name
// has no extension
static void resolve(const char* name, const char* dir, char* out, size_t cap) {
    bool abs = (name[0] && name[1] == ':') || name[0] == '\\' || name[0] == '/';
    if (abs || !dir || !dir[0]) _snprintf_s(out, cap, _TRUNCATE, "%s", name);
    else _snprintf_s(out, cap, _TRUNCATE, "%s\\%s", dir, name);
    if (!has_ext(out)) strncat_s(out, cap, ".png", _TRUNCATE);
}
// "<dir>\<file>.png" + sec -> "<dir>\<file>_<sec>.png"
static void suffixed(const char* path, double sec, char* out, size_t cap) {
    char base[MAX_PATH];
    strncpy_s(base, path, _TRUNCATE);
    const char* ext = ".png";
    char extb[32] = "";
    if (has_ext(base)) {
        char* dot = strrchr(base, '.');
        strncpy_s(extb, dot, _TRUNCATE);
        ext = extb;
        *dot = 0;
    }
    _snprintf_s(out, cap, _TRUNCATE, "%s_%g%s", base, sec, ext);
}
static void add_locked(const char* path, double rel, ULONGLONG due, int state) {
    if (g_nshots >= (int)(sizeof g_shots / sizeof *g_shots)) {
        say("queue full (64): %s dropped", path);
        return;
    }
    Shot& s = g_shots[g_nshots++];
    strncpy_s(s.path, path, _TRUNCATE);
    s.rel = rel;
    s.due = due;
    s.state = state;
    if (state == DUE) {
        InterlockedIncrement(&g_ndue);
        if (due < g_next_due) g_next_due = due;
    }
}
// path + "s[,s...]": one shot per time, at anchor + s seconds; with several times the files are <stem>_<s><ext>
static int add_timed(const char* path, const char* list) {
    double t[32];
    int n = 0;
    for (const char* p = list; p && *p && n < 32;) {
        char* e;
        double v = strtod(p, &e);
        if (e == p) break;
        t[n++] = v < 0 ? 0 : v;
        while (*e == ' ' || *e == ',' || *e == ';') ++e;
        p = e;
    }
    if (!n) t[n++] = 10;
    AcquireSRWLockExclusive(&g_lock);
    bool late = g_anchored != 0;
    for (int i = 0; i < n; ++i) {
        char p[MAX_PATH];
        if (n > 1) suffixed(path, t[i], p, sizeof p);
        else resolve(path, nullptr, p, sizeof p);
        add_locked(p, t[i], late ? GetTickCount64() + (ULONGLONG)(t[i] * 1000) : 0, late ? DUE : WAIT_ANCHOR);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return n;
}
// the zero point of the add_timed() shots (first call wins)
static bool anchor(const char* why) {
    if (InterlockedExchange(&g_anchored, 1)) return false;
    AcquireSRWLockExclusive(&g_lock);
    ULONGLONG now = GetTickCount64();
    int n = 0;
    for (int i = 0; i < g_nshots; ++i) {
        Shot& s = g_shots[i];
        if (s.state != WAIT_ANCHOR) continue;
        s.due = now + (ULONGLONG)(s.rel * 1000);
        s.state = DUE;
        InterlockedIncrement(&g_ndue);
        if (s.due < g_next_due) g_next_due = s.due;
        ++n;
    }
    ReleaseSRWLockExclusive(&g_lock);
    say("anchor: %s at t=+%.1fs (frame %ld): %d timed shot(s) scheduled", why, (now - g_t0) / 1000.0, g_frame, n);
    return true;
}
// a shot at the first Present at least delay_ms from now
static void request(const char* path, DWORD delay_ms = 0) {
    AcquireSRWLockExclusive(&g_lock);
    add_locked(path, 0, GetTickCount64() + delay_ms, DUE);
    ReleaseSRWLockExclusive(&g_lock);
    say("requested %s (next Present%s)", path, delay_ms ? " after the delay" : "");
    const char* base = path;
    for (const char* q = path; *q; ++q)
        if (*q == '\\' || *q == '/') base = q + 1;
    if (!_strnicmp(base, "d3d_", 4)) InterlockedExchange(&g_detail_req, 1);
}

// ---- PNG (8-bit RGB, no filtering, stored deflate) -------------------------------------------------------------
static unsigned g_crc[256];
static unsigned crc32_of(const unsigned char* p, size_t n, unsigned c = 0xffffffffu) {
    if (!g_crc[1])
        for (unsigned i = 0; i < 256; ++i) {
            unsigned v = i;
            for (int k = 0; k < 8; ++k) v = (v & 1) ? 0xedb88320u ^ (v >> 1) : v >> 1;
            g_crc[i] = v;
        }
    for (size_t i = 0; i < n; ++i) c = g_crc[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c;
}
static unsigned char* put32(unsigned char* o, unsigned v) {
    o[0] = (unsigned char)(v >> 24); o[1] = (unsigned char)(v >> 16); o[2] = (unsigned char)(v >> 8); o[3] = (unsigned char)v;
    return o + 4;
}
static void make_parent_dirs(const wchar_t* path) {
    wchar_t tmp[MAX_PATH];
    wcsncpy_s(tmp, path, _TRUNCATE);
    for (wchar_t* p = tmp + 1; *p; ++p)
        if ((*p == L'\\' || *p == L'/') && p[-1] != L':') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(tmp, nullptr);
            *p = c;
        }
}
// raw: h rows of (filter byte 0 + 3*w bytes)
static bool write_png(const char* path, unsigned w, unsigned h, const unsigned char* raw) {
    size_t rawlen = (size_t)h * (1 + 3 * (size_t)w);
    size_t nblk = rawlen ? (rawlen + 65534) / 65535 : 1;
    size_t idat = 2 + rawlen + 5 * nblk + 4;
    if (idat > 0x7fffffffu) return false;
    size_t total = 8 + (12 + 13) + (12 + idat) + 12;
    unsigned char* buf = (unsigned char*)malloc(total);
    if (!buf) return false;
    unsigned char* o = buf;
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    memcpy(o, sig, 8); o += 8;
    // IHDR
    o = put32(o, 13);
    unsigned char* ct = o;
    memcpy(o, "IHDR", 4); o += 4;
    o = put32(o, w);
    o = put32(o, h);
    *o++ = 8; *o++ = 2; *o++ = 0; *o++ = 0; *o++ = 0;   // 8-bit, truecolour, deflate, no filter set, no interlace
    o = put32(o, crc32_of(ct, (size_t)(o - ct)) ^ 0xffffffffu);
    // IDAT: zlib header (deflate, 32K window, no dict, check bits ok), stored blocks, adler32
    o = put32(o, (unsigned)idat);
    ct = o;
    memcpy(o, "IDAT", 4); o += 4;
    *o++ = 0x78; *o++ = 0x01;
    unsigned a = 1, b = 0;
    size_t left = rawlen, at = 0;
    do {
        unsigned len = left > 65535 ? 65535u : (unsigned)left;
        *o++ = left <= 65535 ? 1 : 0;   // BFINAL on the last block, BTYPE 00 (stored)
        *o++ = (unsigned char)len; *o++ = (unsigned char)(len >> 8);
        *o++ = (unsigned char)~len; *o++ = (unsigned char)(~len >> 8);
        memcpy(o, raw + at, len);
        for (unsigned i = 0; i < len;) {   // adler32, reduced every 5552 bytes (no overflow)
            unsigned chunk = len - i < 5552 ? len - i : 5552;
            for (unsigned k = 0; k < chunk; ++k) { a += o[i + k]; b += a; }
            a %= 65521; b %= 65521;
            i += chunk;
        }
        o += len; at += len; left -= len;
    } while (left);
    o = put32(o, (b << 16) | a);
    o = put32(o, crc32_of(ct, (size_t)(o - ct)) ^ 0xffffffffu);
    // IEND
    o = put32(o, 0);
    ct = o;
    memcpy(o, "IEND", 4); o += 4;
    o = put32(o, crc32_of(ct, 4) ^ 0xffffffffu);
    // write <path>.tmp, then rename: a reader never sees half a file
    wchar_t wp[MAX_PATH], wt[MAX_PATH + 8];
    bool ok = MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH) > 0;
    if (ok) {
        make_parent_dirs(wp);
        swprintf_s(wt, L"%s.tmp", wp);
        HANDLE f = CreateFileW(wt, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        ok = f != INVALID_HANDLE_VALUE;
        if (ok) {
            DWORD wr = 0;
            ok = WriteFile(f, buf, (DWORD)(o - buf), &wr, nullptr) && wr == (DWORD)(o - buf);
            CloseHandle(f);
            ok = ok && MoveFileExW(wt, wp, MOVEFILE_REPLACE_EXISTING);
        }
    }
    free(buf);
    return ok;
}

// ---- back buffer -> RGB ----------------------------------------------------------------------------------------
static float half_to_float(unsigned short v) {
    unsigned s = (v >> 15) & 1, e = (v >> 10) & 0x1f, m = v & 0x3ff, bits;
    if (e == 0) bits = s << 31;   // zero / denormal flushed
    else if (e == 31) bits = (s << 31) | 0x7f800000u | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static unsigned char unit8(float f) {
    if (!(f > 0)) return 0;   // also NaN
    if (f >= 1) return 255;
    return (unsigned char)(f * 255.0f + 0.5f);
}
// 0 = unsupported, else the layout: 1 RGBA8, 2 BGRA8/BGRX8, 3 RGB10A2, 4 RGBA16F
static int layout_of(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 1;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 2;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 4;
    default: return 0;
    }
}
static DXGI_FORMAT typed_of(DXGI_FORMAT f) {   // ResolveSubresource needs a typed format
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

static void capture(IDXGISwapChain* sc, LONG frame, char (*paths)[MAX_PATH], int npaths) {
    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    if (FAILED(hr) || !bb) {
        say("%s: IDXGISwapChain::GetBuffer(0) failed hr=0x%08lx", paths[0], (unsigned long)hr);
        return;
    }
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    int lay = layout_of(td.Format);
    ID3D11Device* dv = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    bb->GetDevice(&dv);
    if (dv) dv->GetImmediateContext(&ctx);
    ID3D11Texture2D* src = bb, * resolved = nullptr, * st = nullptr;
    unsigned char* raw = nullptr;
    unsigned w = td.Width, h = td.Height;
    size_t stride = 1 + 3 * (size_t)w;
    unsigned long long nonblack = 0, sum[3] = {0, 0, 0};
    const char* fail = nullptr;
    if (!lay) fail = "unsupported back-buffer format (supported: RGBA8, BGRA8/BGRX8, RGB10A2, RGBA16F)";
    else if (!dv || !ctx) fail = "no device / immediate context";
    if (!fail && td.SampleDesc.Count > 1) {   // multisampled: resolve into a single-sample texture first
        D3D11_TEXTURE2D_DESC rd = td;
        rd.SampleDesc.Count = 1; rd.SampleDesc.Quality = 0; rd.MipLevels = 1; rd.ArraySize = 1;
        rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = 0; rd.CPUAccessFlags = 0; rd.MiscFlags = 0;
        rd.Format = typed_of(td.Format);
        if (SUCCEEDED(dv->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            ctx->ResolveSubresource(resolved, 0, bb, 0, rd.Format);
            src = resolved;
        } else {
            fail = "cannot create the resolve texture";
        }
    }
    if (!fail) {
        D3D11_TEXTURE2D_DESC sd = td;
        sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        if (resolved) sd.Format = typed_of(td.Format);
        if (FAILED(dv->CreateTexture2D(&sd, nullptr, &st)) || !st) fail = "cannot create the staging texture";
    }
    if (!fail) {
        ctx->CopySubresourceRegion(st, 0, 0, 0, 0, src, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);   // waits for the copy
        if (FAILED(hr)) {
            fail = "Map of the staging texture failed";
        } else {
            raw = (unsigned char*)malloc(stride * h);
            if (!raw) fail = "out of memory";
            for (unsigned y = 0; raw && y < h; ++y) {
                const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                unsigned char* o = raw + (size_t)y * stride;
                *o++ = 0;   // PNG filter: none
                for (unsigned x = 0; x < w; ++x, o += 3) {
                    switch (lay) {
                    case 1: o[0] = row[4 * x]; o[1] = row[4 * x + 1]; o[2] = row[4 * x + 2]; break;
                    case 2: o[0] = row[4 * x + 2]; o[1] = row[4 * x + 1]; o[2] = row[4 * x]; break;
                    case 3: {
                        unsigned v;
                        memcpy(&v, row + 4 * x, 4);
                        o[0] = (unsigned char)((v & 1023) >> 2);
                        o[1] = (unsigned char)(((v >> 10) & 1023) >> 2);
                        o[2] = (unsigned char)(((v >> 20) & 1023) >> 2);
                        break;
                    }
                    default: {
                        const unsigned short* hp = (const unsigned short*)(row + 8 * x);
                        o[0] = unit8(half_to_float(hp[0])); o[1] = unit8(half_to_float(hp[1])); o[2] = unit8(half_to_float(hp[2]));
                    }
                    }
                    nonblack += (o[0] | o[1] | o[2]) != 0;
                    sum[0] += o[0]; sum[1] += o[1]; sum[2] += o[2];
                }
            }
            ctx->Unmap(st, 0);
        }
    }
    double t = (GetTickCount64() - g_t0) / 1000.0;
    double npx = (double)w * h;
    for (int i = 0; i < npaths; ++i) {
        if (fail) {
            say("%s: FAILED (%s) %ux%u fmt=%d samples=%u frame=%ld t=+%.1fs", paths[i], fail, w, h, (int)td.Format,
                td.SampleDesc.Count, frame, t);
            continue;
        }
        bool ok = write_png(paths[i], w, h, raw);
        say("%s %s %ux%u fmt=%d frame=%ld t=+%.1fs nonblack=%.4f mean=(%.1f,%.1f,%.1f)", paths[i],
            ok ? "written" : "WRITE FAILED", w, h, (int)td.Format, frame, t, npx ? nonblack / npx : 0.0,
            npx ? sum[0] / npx : 0.0, npx ? sum[1] / npx : 0.0, npx ? sum[2] / npx : 0.0);
    }
    free(raw);
    if (st) st->Release();
    if (resolved) resolved->Release();
    if (ctx) ctx->Release();
    if (dv) dv->Release();
    bb->Release();
}

// Call from a Present hook, before the real Present (the back buffer then holds the finished frame).
static void on_present(IDXGISwapChain* sc) {
    LONG f = InterlockedIncrement(&g_frame);
    reccap::on_present(sc);   // video recording (no-op unless `rec` runs)
    if (!g_ndue || GetTickCount64() < g_next_due || !sc) return;
    char paths[8][MAX_PATH];
    int n = 0;
    AcquireSRWLockExclusive(&g_lock);
    ULONGLONG now = GetTickCount64(), next = ~0ull;
    for (int i = 0; i < g_nshots; ++i) {
        Shot& s = g_shots[i];
        if (s.state != DUE) continue;
        if (s.due <= now && n < 8) {
            strncpy_s(paths[n++], s.path, _TRUNCATE);
            s.state = DONE;
            InterlockedDecrement(&g_ndue);
        } else if (s.due < next) {
            next = s.due;
        }
    }
    g_next_due = next;
    ReleaseSRWLockExclusive(&g_lock);
    if (n) capture(sc, f, paths, n);
}

// ---- standalone Present hook (when d3dtrace.h does not own it) -------------------------------------------------
enum { kPresent = 8 };   // IDXGISwapChain: IUnknown 0-2, IDXGIObject 3-6, GetDevice 7, Present 8
typedef HRESULT(STDMETHODCALLTYPE* Present_t)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(WINAPI* CreateDS_t)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
                                    ID3D11DeviceContext**);
static CreateDS_t g_create;
static void* volatile g_orig_present;   // what our hook calls (an overlay's hook after a take-over)
static void* g_real_present;            // the slot's value at our first patch: the target of a re-entered call
static void** volatile g_sc_vt;
static volatile DWORD g_in_tid;
static volatile LONG g_watching;

static HRESULT STDMETHODCALLTYPE h_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    DWORD me = GetCurrentThreadId();
    if (g_in_tid == me) return ((Present_t)g_real_present)(sc, sync, flags);   // nested through a chained hook
    g_in_tid = me;
    on_present(sc);
    // test runs live on a private (never visible) desktop, where (since a session lock/unlock, 11-08 12:22) every
    // Present returns DXGI_STATUS_OCCLUDED and a vsync'd Present (retail passes sync 1) is paced at ~4 Hz: retail
    // baselines ran at a flat 3.8 fps. Present without vsync while the last one came back occluded (measured: 44 fps)
    static volatile LONG occluded = 0, nsync = 0;
    if (InterlockedIncrement(&nsync) <= 3) say("Present sync interval %u flags 0x%x", sync, flags);
    UINT use_sync = occluded ? 0 : sync;
    HRESULT hr = ((Present_t)g_orig_present)(sc, use_sync, flags);
    occluded = hr == 0x087A0001;
    g_in_tid = 0;
    // retail throttles (~250 ms per frame) while Present reports DXGI_STATUS_OCCLUDED (0x087A0001): log non-S_OK
    // results (first 10, then every 500th) to tell a throttled baseline from a real slowdown
    if (hr != S_OK) {
        static volatile LONG nbad = 0;
        LONG k = InterlockedIncrement(&nbad);
        if (k <= 10 || k % 500 == 0)
            say("Present returned 0x%08lx (#%ld, frame %ld)%s", (unsigned long)hr, k, g_frame,
                hr == 0x087A0001 ? " DXGI_STATUS_OCCLUDED (next Presents without vsync)" : "");
    }
    return hr;
}
static void put_slot(void** slot, void* to, void* expect) {
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);   // left writable: other hookers race us
    InterlockedCompareExchangePointer(slot, to, expect);
}
static void module_of(void* p, char* out, size_t cap) {
    HMODULE m = nullptr;
    strncpy_s(out, cap, "?", _TRUNCATE);
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)p, &m) && m) {
        char full[MAX_PATH];
        if (GetModuleFileNameA(m, full, MAX_PATH)) {
            const char* bn = strrchr(full, '\\');
            strncpy_s(out, cap, bn ? bn + 1 : full, _TRUNCATE);
        }
    }
}
static DWORD WINAPI watch_thread(void*) {
    for (int retakes = 0;;) {
        Sleep(250);
        void** vt = g_sc_vt;
        if (!vt) continue;
        void* cur = vt[kPresent];
        if (cur == (void*)h_present) continue;
        char mod[MAX_PATH];
        module_of(cur, mod, sizeof mod);
        if (++retakes > 50) {
            say("Present slot taken over again (by %s): 50 re-takes, giving up -- later shots may not fire", mod);
            return 0;
        }
        say("Present slot taken over at frame %ld by %s: re-hooked, chaining to it", g_frame, mod);
        g_orig_present = cur;
        put_slot(&vt[kPresent], (void*)h_present, cur);
    }
}
static void hook_swapchain(IDXGISwapChain* sc) {
    void** vt = *(void***)sc;
    void* cur = vt[kPresent];
    if (cur != (void*)h_present) {
        if (!g_real_present) g_real_present = cur;
        g_orig_present = cur;
        put_slot(&vt[kPresent], (void*)h_present, cur);
    }
    g_sc_vt = vt;
    if (!InterlockedExchange(&g_watching, 1)) {
        HANDLE th = CreateThread(nullptr, 0, watch_thread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
    }
}
static HRESULT WINAPI h_create(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT fl, const D3D_FEATURE_LEVEL* lv, UINT nlv,
                               UINT sdk, const DXGI_SWAP_CHAIN_DESC* scd, IDXGISwapChain** sc, ID3D11Device** dev,
                               D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_create(a, t, m, fl, lv, nlv, sdk, scd, sc, dev, got, ctx);
    if (SUCCEEDED(hr) && sc && *sc) {
        hook_swapchain(*sc);
        say("D3D11CreateDeviceAndSwapChain: swap chain %p, buffers %ux%u fmt=%d samples=%u x%u, windowed=%d effect=%d: "
            "Present hooked", (void*)*sc, scd ? scd->BufferDesc.Width : 0, scd ? scd->BufferDesc.Height : 0,
            scd ? (int)scd->BufferDesc.Format : -1, scd ? scd->SampleDesc.Count : 0, scd ? scd->BufferCount : 0,
            scd ? scd->Windowed : -1, scd ? (int)scd->SwapEffect : -1);
    } else {
        say("D3D11CreateDeviceAndSwapChain failed hr=0x%08lx: no shots", (unsigned long)hr);
    }
    return hr;
}
static void** main_iat_slot(const char* dll, const char* fn) {
    char* base = (char*)GetModuleHandleA(nullptr);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress) return nullptr;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); d->Name; ++d) {
        if (_stricmp(base + d->Name, dll)) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (!strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, fn))
                return (void**)&slots->u1.Function;
        }
    }
    return nullptr;
}
// Make sure on_present() runs on every Present; call before the game creates its device (WinMain entry).
static bool hook_present() {
    if (g_trace_owns) {
        say("Present: d3dtrace's hook calls the shot code");
        return true;
    }
    if (g_create) return true;
    void** s = main_iat_slot("d3d11.dll", "D3D11CreateDeviceAndSwapChain");
    if (!s || !*s) {
        say("no d3d11!D3D11CreateDeviceAndSwapChain import in the main module: no shots");
        return false;
    }
    g_create = (CreateDS_t)*s;   // chain to whatever the slot holds
    DWORD old;
    VirtualProtect(s, sizeof(void*), PAGE_READWRITE, &old);
    *s = (void*)h_create;
    VirtualProtect(s, sizeof(void*), old, &old);
    say("D3D11CreateDeviceAndSwapChain import hooked; Present is hooked when the device is created");
    return true;
}

// ---- in-game anchor --------------------------------------------------------------------------------------------
static PtrFn g_player_fn, g_ui_fn;
// player (TESObjectREFR) parentCell +0x60 and loadedData +0x68 set, UI numPausesGame (+0x160) == 0
static int read_ingame() {   // no C++ objects here: __try only
    __try {
        char* p = g_player_fn ? (char*)g_player_fn() : nullptr;
        if (!p || !*(void**)(p + 0x60) || !*(void**)(p + 0x68)) return 0;
        if (g_ui_fn) {
            char* ui = (char*)g_ui_fn();
            if (!ui || *(unsigned*)(ui + 0x160) != 0) return 0;
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
static DWORD WINAPI ingame_thread(void*) {
    ULONGLONG since = 0;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (!read_ingame()) since = 0;
        else if (!since) since = now;
        else if (now - since >= 2000) {
            anchor("in game (player in a cell with 3D, no pausing menu, for 2 s)");
            return 0;
        }
        Sleep(50);
    }
}
static void start_ingame_watch(PtrFn player, PtrFn ui) {
    g_player_fn = player;
    g_ui_fn = ui;
    HANDLE th = CreateThread(nullptr, 0, ingame_thread, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}

}  // namespace d3dshot
