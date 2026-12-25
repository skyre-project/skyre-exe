// xa2trace.h -- log what Skyrim SE hands XAudio2 2.7 (OUR scaffolding, GPL-3.0-or-later). Shared by the boot host
// (BOOT_XA2TRACE=<file>) and the retail capture proxy (capture.ini `xa2trace = <file>`), so the two logs can be diffed
// with tools/capture/xa2diff.py -- the audio counterpart of d3dtrace.h.
//
// Skyrim creates the engine through CoCreateInstance(CLSID_XAudio2) (see mute.h). The hooks wrap, in the engine's
// vtable: CreateSourceVoice (slot 8), CreateSubmixVoice (9) and CreateMasteringVoice (10); in the voice vtables
// (patched once per vtable, so every voice of that class is covered): SetOutputMatrix (16 of IXAudio2Voice),
// SetVolume (12), SetFrequencyRatio (26), Start (19), Stop (20), SubmitSourceBuffer (21), FlushSourceBuffers (22)
// and DestroyVoice (18). One line per call:
//   XA2 <ms> create <voice> fmt=<tag> ch=<n> rate=<hz> bits=<n> align=<n> flags=<x> maxratio=<f> [ext...]
//   XA2 <ms> submix <voice> ch=<n> rate=<hz> flags=<x> stage=<n>     XA2 <ms> master <voice> ch=<n> rate=<hz>
//   XA2 <ms> submit <voice> bytes=<n> hash=<fnv64 of the first 4 KB> flags=<x> play=<begin>+<len> loop=<begin>+<len>x<count>
//   XA2 <ms> vol <voice> <f> op=<n>        XA2 <ms> ratio <voice> <f> op=<n>        XA2 <ms> start|stop <voice> flags=<x> op=<n>
//   XA2 <ms> matrix <voice> dst=<voice> <src>x<dst>: <coefficients>     XA2 <ms> flush|destroy <voice>
// Volume / ratio / matrix lines are rate-limited per voice (a change, or every 50th call) to keep the log readable.
// Checks (the XAudio2 2.7 debug engine needs the June 2010 DirectX SDK's debug DLL, so these stand in for it): every
// call is validated against the voice's format and XAudio2's rules -- PCM block align / byte rate, buffer size a whole
// number of blocks, play and loop ranges inside the buffer, loop count, END_OF_STREAM-only flags, volume finite and
// <= 1 (louder than unity is legal but suspicious here), frequency ratio inside (0, maxratio], output matrix sized to
// the source and destination voices with finite coefficients, and any failed HRESULT. Each kind of problem prints as
//   XA2 <ms> WARN <kind> <voice> <detail>        (the first 20 of each kind; a count line every 100th after that)
#pragma once
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <string>
#include <stdarg.h>

namespace xa2trace {
typedef HRESULT(WINAPI* CoCreateInstance_t)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
typedef bool (*Redirect_t)(const char* dll, const char* fn, void* hook);
static const GUID CLSID_7 = {0x5a508685, 0xa254, 0x4fba, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}};
static const GUID CLSID_7D = {0xdb05ea35, 0x0329, 0x4d4b, {0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52}};

#pragma pack(push, 1)
struct WaveFmt {   // WAVEFORMATEX
    WORD tag, channels;
    DWORD rate, bytesPerSec;
    WORD blockAlign, bits, cbSize;
};
#pragma pack(pop)
struct Buffer {    // XAUDIO2_BUFFER
    UINT32 flags, bytes;
    const BYTE* data;
    UINT32 playBegin, playLength, loopBegin, loopLength, loopCount;
    void* context;
};

static FILE* g_out;
static CRITICAL_SECTION g_cs;
static DWORD g_t0;
static void* g_orig[32];               // engine slots
static std::map<void**, void**>* g_vorig;   // voice vtable -> copy of its original slots
struct Last { float vol = -1, ratio = -1; unsigned nvol = 0, nratio = 0, nmat = 0; };
static std::map<void*, Last>* g_last;
struct Voice { unsigned tag = 0, ch = 0, rate = 0, align = 0, bits = 0; float maxratio = 0; bool source = false; };
static std::map<void*, Voice>* g_voice;                // what each voice was created as
static void* g_master;
static std::map<std::string, unsigned>* g_warns;

static void line(const char* fmt, ...) {
    if (!g_out) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1] = 0;
    EnterCriticalSection(&g_cs);
    fprintf(g_out, "XA2 %lu %s\n", GetTickCount() - g_t0, buf);
    fflush(g_out);
    LeaveCriticalSection(&g_cs);
}
static void warn(const char* kind, void* v, const char* fmt, ...) {
    char d[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(d, sizeof d - 1, fmt, ap);
    va_end(ap);
    d[sizeof d - 1] = 0;
    EnterCriticalSection(&g_cs);
    unsigned n = ++(*g_warns)[kind];
    LeaveCriticalSection(&g_cs);
    if (n <= 20) line("WARN %s %p %s", kind, v, d);
    else if (n % 100 == 0) line("WARN %s (%u so far)", kind, n);
}
static Voice voice_of(void* v) {
    EnterCriticalSection(&g_cs);
    auto it = g_voice->find(v);
    Voice r = it == g_voice->end() ? Voice() : it->second;
    LeaveCriticalSection(&g_cs);
    return r;
}
static void remember(void* v, const Voice& x) {
    EnterCriticalSection(&g_cs);
    (*g_voice)[v] = x;
    LeaveCriticalSection(&g_cs);
}
static unsigned long long fnv(const BYTE* p, UINT32 n) {
    unsigned long long h = 1469598103934665603ull;
    for (UINT32 i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static void** orig_of(void* voice) {
    void** vt = *(void***)voice;
    EnterCriticalSection(&g_cs);
    auto it = g_vorig->find(vt);
    void** o = it == g_vorig->end() ? nullptr : it->second;
    LeaveCriticalSection(&g_cs);
    return o;
}
static void patch(void** vt, int slot, void* to) {
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old);
    vt[slot] = to;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
}

// ---- voice methods (IXAudio2Voice / IXAudio2SourceVoice, 2.7 layout: no IUnknown) ----
typedef HRESULT(WINAPI* SetVolume_t)(void*, float, UINT32);
typedef HRESULT(WINAPI* SetMatrix_t)(void*, void*, UINT32, UINT32, const float*, UINT32);
typedef HRESULT(WINAPI* StartStop_t)(void*, UINT32, UINT32);
typedef HRESULT(WINAPI* Submit_t)(void*, const Buffer*, const void*);
typedef HRESULT(WINAPI* Plain_t)(void*);
typedef void(WINAPI* Destroy_t)(void*);
static HRESULT WINAPI v_volume(void* v, float f, UINT32 op) {
    Last& l = (*g_last)[v];
    if (f != l.vol || ++l.nvol % 50 == 0) line("vol %p %.5f op=%u", v, f, op);
    l.vol = f;
    if (!(f == f) || f > 1.0f || f < -1.0f) warn("volume", v, "%g (not finite, or louder than unity)", f);
    HRESULT hr = ((SetVolume_t)orig_of(v)[12])(v, f, op);
    if (FAILED(hr)) warn("hresult", v, "SetVolume(%g) -> %08lx", f, (unsigned long)hr);
    return hr;
}
static HRESULT WINAPI v_ratio(void* v, float f, UINT32 op) {
    Last& l = (*g_last)[v];
    if (f != l.ratio || ++l.nratio % 50 == 0) line("ratio %p %.5f op=%u", v, f, op);
    l.ratio = f;
    Voice x = voice_of(v);
    if (!(f > 0.0f) || (x.maxratio > 0 && f > x.maxratio + 1e-4f))
        warn("ratio", v, "%g outside (0, maxratio %g]", f, x.maxratio);
    HRESULT hr = ((SetVolume_t)orig_of(v)[26])(v, f, op);
    if (FAILED(hr)) warn("hresult", v, "SetFrequencyRatio(%g) -> %08lx", f, (unsigned long)hr);
    return hr;
}
static HRESULT WINAPI v_matrix(void* v, void* dst, UINT32 src, UINT32 dch, const float* m, UINT32 op) {
    Last& l = (*g_last)[v];
    if (l.nmat++ % 50 == 0 && m) {
        char b[512];
        int n = 0;
        for (UINT32 i = 0; i < src * dch && i < 16 && n < 480; ++i) n += sprintf(b + n, " %.4f", m[i]);
        b[n] = 0;
        line("matrix %p dst=%p %ux%u:%s op=%u", v, dst, src, dch, b, op);
    }
    Voice sv = voice_of(v), dv = voice_of(dst ? dst : g_master);
    if (sv.ch && src != sv.ch) warn("matrix", v, "%u source channels, the voice has %u", src, sv.ch);
    if (dv.ch && dch != dv.ch) warn("matrix", v, "%u destination channels, the destination voice has %u", dch, dv.ch);
    if (m)
        for (UINT32 i = 0; i < src * dch && i < 64; ++i)
            if (!(m[i] == m[i]) || m[i] > 1.0f || m[i] < -1.0f) { warn("matrix", v, "coefficient [%u] = %g", i, m[i]); break; }
    HRESULT hr = ((SetMatrix_t)orig_of(v)[16])(v, dst, src, dch, m, op);
    if (FAILED(hr)) warn("hresult", v, "SetOutputMatrix(%ux%u) -> %08lx", src, dch, (unsigned long)hr);
    return hr;
}
static HRESULT WINAPI v_start(void* v, UINT32 f, UINT32 op) {
    line("start %p flags=%x op=%u", v, f, op);
    return ((StartStop_t)orig_of(v)[19])(v, f, op);
}
static HRESULT WINAPI v_stop(void* v, UINT32 f, UINT32 op) {
    line("stop %p flags=%x op=%u", v, f, op);
    return ((StartStop_t)orig_of(v)[20])(v, f, op);
}
static HRESULT WINAPI v_submit(void* v, const Buffer* b, const void* wma) {
    if (b)
        line("submit %p bytes=%u hash=%016llx flags=%x play=%u+%u loop=%u+%ux%u wma=%d", v, b->bytes,
             b->data ? fnv(b->data, b->bytes < 4096 ? b->bytes : 4096) : 0ull, b->flags, b->playBegin, b->playLength,
             b->loopBegin, b->loopLength, b->loopCount, wma != nullptr);
    if (b) {
        Voice x = voice_of(v);
        if (b->flags & ~0x40u) warn("buffer", v, "flags %x (only END_OF_STREAM 0x40 is defined)", b->flags);
        if (!b->bytes || !b->data) warn("buffer", v, "empty buffer (bytes %u, data %p)", b->bytes, b->data);
        if (x.tag == 1 && x.align) {
            UINT32 samples = b->bytes / x.align;
            if (b->bytes % x.align) warn("buffer", v, "%u bytes is not a whole number of %u-byte blocks", b->bytes, x.align);
            UINT32 pend = b->playLength ? b->playBegin + b->playLength : samples;
            if (pend > samples || b->playBegin >= samples)
                warn("buffer", v, "play %u+%u outside the %u samples", b->playBegin, b->playLength, samples);
            if (b->loopCount) {
                UINT32 lend = b->loopLength ? b->loopBegin + b->loopLength : pend;
                if (b->loopBegin < b->playBegin || lend > pend || b->loopBegin >= lend)
                    warn("buffer", v, "loop %u+%u outside play %u..%u", b->loopBegin, b->loopLength, b->playBegin, pend);
                if (b->loopCount > 254 && b->loopCount != 255) warn("buffer", v, "loop count %u", b->loopCount);
            }
        }
    }
    HRESULT hr = ((Submit_t)orig_of(v)[21])(v, b, wma);
    if (FAILED(hr)) warn("hresult", v, "SubmitSourceBuffer -> %08lx", (unsigned long)hr);
    return hr;
}
static HRESULT WINAPI v_flush(void* v) {
    line("flush %p", v);
    return ((Plain_t)orig_of(v)[22])(v);
}
static void WINAPI v_destroy(void* v) {
    line("destroy %p", v);
    ((Destroy_t)orig_of(v)[18])(v);
}
static void hook_voice(void* voice, bool source) {
    void** vt = *(void***)voice;
    EnterCriticalSection(&g_cs);
    bool fresh = g_vorig->find(vt) == g_vorig->end();
    if (fresh) {
        void** copy = new void*[32];
        memcpy(copy, vt, sizeof(void*) * (source ? 29 : 19));
        (*g_vorig)[vt] = copy;
    }
    LeaveCriticalSection(&g_cs);
    if (!fresh) return;
    patch(vt, 12, (void*)v_volume);
    patch(vt, 16, (void*)v_matrix);
    patch(vt, 18, (void*)v_destroy);
    if (source) {
        patch(vt, 19, (void*)v_start);
        patch(vt, 20, (void*)v_stop);
        patch(vt, 21, (void*)v_submit);
        patch(vt, 22, (void*)v_flush);
        patch(vt, 26, (void*)v_ratio);
    }
}

// ---- engine methods (IXAudio2 2.7: IUnknown 0-2, ..., CreateSourceVoice 8, CreateSubmixVoice 9, CreateMasteringVoice 10) ----
typedef HRESULT(WINAPI* CreateSource_t)(void*, void**, const WaveFmt*, UINT32, float, void*, const void*, const void*);
typedef HRESULT(WINAPI* CreateSubmix_t)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*, const void*);
typedef HRESULT(WINAPI* CreateMaster_t)(void*, void**, UINT32, UINT32, UINT32, UINT32, const void*);
static HRESULT WINAPI e_source(void* xa, void** out, const WaveFmt* f, UINT32 flags, float maxr, void* cb, const void* sends,
                               const void* chain) {
    HRESULT hr = ((CreateSource_t)g_orig[8])(xa, out, f, flags, maxr, cb, sends, chain);
    if (f)
        line("create %p fmt=%u ch=%u rate=%lu bits=%u align=%u bps=%lu cb=%u flags=%x maxratio=%.3f sends=%d hr=%lx",
             out ? *out : nullptr, f->tag, f->channels, f->rate, f->bits, f->blockAlign, f->bytesPerSec, f->cbSize, flags, maxr,
             sends != nullptr, hr);
    if (FAILED(hr)) warn("hresult", nullptr, "CreateSourceVoice -> %08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && out && *out && f) {
        Voice x;
        x.tag = f->tag; x.ch = f->channels; x.rate = f->rate; x.align = f->blockAlign; x.bits = f->bits; x.maxratio = maxr;
        x.source = true;
        remember(*out, x);
        if (f->tag == 1) {
            if (f->blockAlign != f->channels * f->bits / 8 || f->bytesPerSec != f->rate * f->blockAlign)
                warn("format", *out, "PCM ch %u bits %u: block align %u / byte rate %lu inconsistent", f->channels, f->bits,
                     f->blockAlign, f->bytesPerSec);
            if (f->bits != 8 && f->bits != 16 && f->bits != 24 && f->bits != 32) warn("format", *out, "PCM %u bits", f->bits);
        }
        if (!f->channels || f->channels > 8 || f->rate < 1000 || f->rate > 200000)
            warn("format", *out, "ch %u rate %lu", f->channels, f->rate);
    }
    if (SUCCEEDED(hr) && out && *out) hook_voice(*out, true);
    return hr;
}
static HRESULT WINAPI e_submix(void* xa, void** out, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 stage, const void* sends,
                               const void* chain) {
    HRESULT hr = ((CreateSubmix_t)g_orig[9])(xa, out, ch, rate, flags, stage, sends, chain);
    line("submix %p ch=%u rate=%u flags=%x stage=%u sends=%d chain=%d hr=%lx", out ? *out : nullptr, ch, rate, flags, stage,
         sends != nullptr, chain != nullptr, hr);
    if (SUCCEEDED(hr) && out && *out) {
        Voice x; x.ch = ch; x.rate = rate;
        remember(*out, x);
        hook_voice(*out, false);
    }
    return hr;
}
static HRESULT WINAPI e_master(void* xa, void** out, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 dev, const void* chain) {
    HRESULT hr = ((CreateMaster_t)g_orig[10])(xa, out, ch, rate, flags, dev, chain);
    line("master %p ch=%u rate=%u flags=%x dev=%u hr=%lx", out ? *out : nullptr, ch, rate, flags, dev, hr);
    if (SUCCEEDED(hr) && out && *out) {
        Voice x; x.ch = ch; x.rate = rate;
        remember(*out, x);
        g_master = *out;
        hook_voice(*out, false);
    }
    return hr;
}
// ---- X3DAudioCalculate (x3daudio1_7.dll): when the matrix it computes has a coefficient outside [-1, 1] (or not finite),
// log the listener and the emitter it was given -- a degenerate orientation or distance scaler shows up here ----
struct V3 { float x, y, z; };
struct Listener { V3 front, top, pos, vel; void* cone; };
struct Emitter { void* cone; V3 front, top, pos, vel; float innerRadius, innerAngle; UINT32 channels; float chRadius;
                 float* azimuths; void* volCurve; void* lfeCurve; void* lpfDirect; void* lpfReverb; void* reverbCurve;
                 float distScaler, dopplerScaler; };
struct Dsp { float* matrix; float* delays; UINT32 src, dst; float lpfDirect, lpfReverb, reverb, doppler, angle, distance;
             float emitterVel, listenerVel; };
typedef void(WINAPI* X3DCalc_t)(const void*, const Listener*, const Emitter*, UINT32, Dsp*);
static X3DCalc_t g_x3d;
static void WINAPI x3d_calc(const void* inst, const Listener* l, const Emitter* e, UINT32 flags, Dsp* d) {
    g_x3d(inst, l, e, flags, d);
    if (!d || !d->matrix || !l || !e) return;
    float mx = 0;
    for (UINT32 i = 0; i < d->src * d->dst && i < 64; ++i) {
        float v = d->matrix[i] < 0 ? -d->matrix[i] : d->matrix[i];
        if (!(v == v) || v > mx) mx = (v == v) ? v : 1e30f;
    }
    if (mx <= 1.0001f) return;
    warn("x3d", (void*)e, "matrix max %g (%ux%u, distance %g): listener front (%g %g %g) top (%g %g %g) pos (%g %g %g); emitter "
         "pos (%g %g %g) front (%g %g %g) inner radius %g angle %g ch %u chRadius %g distScaler %g volCurve %p cone %p",
         mx, d->src, d->dst, d->distance, l->front.x, l->front.y, l->front.z, l->top.x, l->top.y, l->top.z, l->pos.x, l->pos.y,
         l->pos.z, e->pos.x, e->pos.y, e->pos.z, e->front.x, e->front.y, e->front.z, e->innerRadius, e->innerAngle, e->channels,
         e->chRadius, e->distScaler, e->volCurve, e->cone);
    if (e->volCurve) {
        const float* const* curve = (const float* const*)e->volCurve;   // X3DAUDIO_DISTANCE_CURVE {points*, count}
        UINT32 n = *(const UINT32*)((const char*)e->volCurve + 8);
        char b[400];
        int k = 0;
        for (UINT32 i = 0; i < n && i < 12 && k < 380; ++i) k += snprintf(b + k, sizeof b - k, " (%g,%g)", curve[0][2 * i], curve[0][2 * i + 1]);
        b[k] = 0;
        warn("x3d-curve", (void*)e, "%u points:%s", n, b);
    }
}
// ---- BOOT_XA2DEBUG / proxy xa2debug: the XAudio2 2.7 DEBUG engine (xaudioD2_7.dll, DirectX SDK June 2010) instead of
// the retail one; its errors and warnings come out through OutputDebugString, which a DBWIN listener thread copies into
// this log as 'XA2 <ms> DEBUG <text>' lines (no debugger needed) ----
static bool g_debug;
struct DebugCfg { UINT32 trace, brk; BOOL thread, fileline, func, timing; };
typedef HRESULT(WINAPI* SetDebug_t)(void*, const DebugCfg*, void*);
static DWORD WINAPI dbwin(void*) {
    HANDLE ready = CreateEventA(nullptr, FALSE, TRUE, "DBWIN_BUFFER_READY");
    HANDLE data = CreateEventA(nullptr, FALSE, FALSE, "DBWIN_DATA_READY");
    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, "DBWIN_BUFFER");
    char* buf = map ? (char*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 4096) : nullptr;
    if (!ready || !data || !buf) { line("trace: DBWIN listener could not start (another debug-output listener?)"); return 0; }
    DWORD me = GetCurrentProcessId();
    for (;;) {
        if (WaitForSingleObject(data, INFINITE) != WAIT_OBJECT_0) break;
        if (*(DWORD*)buf == me) {
            char msg[4096 - 4];
            strncpy_s(msg, buf + 4, _TRUNCATE);
            size_t n = strlen(msg);
            while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) msg[--n] = 0;
            if (n) line("DEBUG %s", msg);
        }
        SetEvent(ready);
    }
    return 0;
}
static CoCreateInstance_t g_next;   // what the import slot held before (the mute hook, or ole32's)
static HRESULT WINAPI co_create(REFCLSID cls, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* out) {
    bool want_debug = g_debug && IsEqualGUID(cls, CLSID_7);
    HRESULT hr = g_next(want_debug ? CLSID_7D : cls, outer, ctx, iid, out);
    if (want_debug && FAILED(hr)) {
        line("trace: the XAudio2 debug engine is not available (hr %08lx); using the retail one", (unsigned long)hr);
        hr = g_next(cls, outer, ctx, iid, out);
    } else if (want_debug && SUCCEEDED(hr) && out && *out) {
        DebugCfg cfg = {0x3 /* errors | warnings */, 0 /* never break: no debugger */, TRUE, TRUE, TRUE, FALSE};
        ((SetDebug_t)(*(void***)*out)[15])(*out, &cfg, nullptr);
        line("trace: XAudio2 DEBUG engine on (errors + warnings, no breaks)");
    }
    if (SUCCEEDED(hr) && out && *out && (IsEqualGUID(cls, CLSID_7) || IsEqualGUID(cls, CLSID_7D)) && !g_orig[8]) {
        void** vt = *(void***)*out;
        memcpy(g_orig, vt, sizeof(void*) * 16);
        patch(vt, 8, (void*)e_source);
        patch(vt, 9, (void*)e_submix);
        patch(vt, 10, (void*)e_master);
        line("engine %p", *out);
    }
    return hr;
}
// patch(hook): point the exe's ole32!CoCreateInstance import at hook and return what it pointed at before (null if not
// imported). Install after mute::install (if any): this wraps whatever the slot holds then.
typedef void* (*Patch_t)(void* hook);
static void install(const char* path, Patch_t patch, Patch_t patch_x3d = nullptr, bool debug_engine = false) {
    if (!path || !*path || !patch) return;
    g_out = fopen(path, "w");
    if (!g_out) return;
    InitializeCriticalSection(&g_cs);
    g_t0 = GetTickCount();
    g_vorig = new std::map<void**, void**>();
    g_last = new std::map<void*, Last>();
    g_voice = new std::map<void*, Voice>();
    g_warns = new std::map<std::string, unsigned>();
    g_next = (CoCreateInstance_t)patch((void*)co_create);
    line(g_next ? "trace start" : "trace: CoCreateInstance not imported");
    g_debug = debug_engine;
    if (g_debug) CreateThread(nullptr, 0, dbwin, nullptr, 0, nullptr);
    if (patch_x3d) g_x3d = (X3DCalc_t)patch_x3d((void*)x3d_calc);
    if (patch_x3d && !g_x3d) { g_x3d = nullptr; line("trace: X3DAudioCalculate not imported"); }
}
}  // namespace xa2trace
