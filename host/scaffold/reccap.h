// reccap.h -- video + sound recording of a test run: a frame sequence read in the D3D11 Present hook and the game's
// final audio mix tapped on the XAudio2 mastering voice (scaffolding, NOT game code; our own code, GPL-3.0-or-later).
// Shared unchanged by the boot host (src/host/boot.cpp) and the retail capture proxy (tools/capture/src/
// capture.cpp); driven by the input script (inputscript.h):
//   <ms> rec <path> [fps=15] [scale=2] [va|v|a]     start recording to <path>.* (absolute path, no spaces)
//   <ms> rec_stop                                   stop and finalise the files (`exit` also stops)
// Used by tools/play/suite.py, which assembles the files with ffmpeg (video, side-by-side ours vs retail, audio
// checks).
//
// Files (all timestamps are ms since `rec`, QueryPerformanceCounter):
//   <path>.rgb        raw RGB24 frames, (back-buffer width / scale) x (height / scale), top row first
//   <path>.vid.txt    "w h fps scale" then one line per frame: "<index> <ms> <present #>"
//   <path>.present.txt one line per Present while recording: "<ms>" (the frame-time channel)
//   <path>.wav        IEEE float32 PCM, the mastering voice's channels and rate (header kept up to date every ~1 s,
//                     so a crash leaves a readable file)
//   <path>.aud.txt    "<rate> <channels> <ms of the first sample>"
// Log lines start with "rec: ".
//
// Video. Frames are taken at most every 1000/fps ms. In Present, BEFORE the real Present, the back buffer (resolved
// first when multisampled) is copied to one of 4 STAGING textures; the copy is mapped two Presents later (so the CPU
// does not wait for the GPU), box-downscaled and converted to RGB24 on the render thread, and handed to the writer
// thread through a bounded queue (frames are dropped and counted when the writer falls behind). Back-buffer formats:
// RGBA8, BGRA8/BGRX8, RGB10A2, RGBA16F (as d3dshot.h).
//
// Sound. With env REC_AUDIO=1 (read when the game creates its mastering voice), attach_mastering() puts our pass-
// through XAPO (in place, float32) on the mastering voice's effect chain (also re-appended when the game sets its own
// chain on that voice). While recording it copies each processed buffer into a lock-free ring that the writer thread
// drains into the WAV. With the tap attached the XAPO itself MUTES (zeroes the buffer after copying), so mute.h leaves
// the voice volume to the game: what is recorded is the mix at the game's own master volume.
#pragma once
#pragma comment(lib, "ole32.lib")   // CoTaskMemAlloc (the XAPO registration properties); the proxy does not link it
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace reccap {

typedef void (*LogFn)(const char* line);
static LogFn g_log;
static void say(const char* fmt, ...) {
    char b[1024];
    int n = _snprintf_s(b, _TRUNCATE, "rec: ");
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(b + n, sizeof b - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (g_log) g_log(b);
    else { fprintf(stderr, "%s\n", b); fflush(stderr); }
}
static void set_log(LogFn fn) { if (!g_log) g_log = fn; }

static LARGE_INTEGER g_qpf;
static double now_ms(LONGLONG t0) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);
    return (double)(c.QuadPart - t0) * 1000.0 / (double)g_qpf.QuadPart;
}

// ---- shared state -----------------------------------------------------------------------------------------------
enum { REC_V = 1, REC_A = 2 };
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile LONG g_active;          // recording (set by start, cleared by stop)
static volatile LONG g_session;         // incremented per start: the render thread resets on a new session
static char g_path[MAX_PATH];
static int g_fps = 15, g_scale = 2, g_flags = REC_V | REC_A;
static LONGLONG g_t0;                    // QPC at start
static HANDLE g_writer, g_wake;
static volatile LONG g_writer_quit;

// ---- audio ring (XAudio2 thread -> writer) --------------------------------------------------------------------
enum { RING = 1 << 22 };                 // floats (16 MB): ~14 s of 6 ch / 48 kHz
static float* g_ring;
static volatile LONG64 g_ring_w, g_ring_r;  // monotonically increasing float indices
static volatile LONG g_aud_rate, g_aud_ch;
static volatile LONG g_aud_lost;        // floats dropped (ring full)
static volatile LONG g_aud_first_set;
static double g_aud_first_ms;
static volatile LONG g_tap_attached;    // our XAPO is on the mastering voice: it mutes, mute.h passes the volume on
static volatile LONG g_tap_calls;

static void ring_push(const float* p, UINT32 n) {
    LONG64 w = g_ring_w, r = g_ring_r;
    if ((LONG64)n > RING - (w - r)) { InterlockedAdd(&g_aud_lost, (LONG)n); return; }
    for (UINT32 i = 0; i < n; ++i) g_ring[(w + i) & (RING - 1)] = p ? p[i] : 0.0f;
    MemoryBarrier();
    g_ring_w = w + n;
}

// ---- the XAPO (XAudio2 2.7 / DirectX SDK June 2010 xapo.h ABI, declared here: no SDK headers needed) ----------
// xapo.h and xaudio2.h both declare their structs under #pragma pack(push, 1): so do we (it moves the pointer in
// EffectChain to offset 4 and makes XapoLockParams 12 bytes)
#pragma pack(push, 1)
struct XapoRegProps {
    CLSID clsid;
    WCHAR FriendlyName[256];
    WCHAR CopyrightInfo[256];
    UINT32 MajorVersion, MinorVersion, Flags;
    UINT32 MinInputBufferCount, MaxInputBufferCount, MinOutputBufferCount, MaxOutputBufferCount;
};
struct WaveFmt { WORD wFormatTag, nChannels; DWORD nSamplesPerSec, nAvgBytesPerSec; WORD nBlockAlign, wBitsPerSample, cbSize; };   // = WAVEFORMATEX (mmreg.h is not in WIN32_LEAN_AND_MEAN)
struct XapoLockParams { const WaveFmt* pFormat; UINT32 MaxFrameCount; };
struct XapoProcParams { void* pBuffer; int BufferFlags; UINT32 ValidFrameCount; };   // 0 = silent, 1 = valid
#pragma pack(pop)
static const GUID IID_IXAPO_27 = {0xA90BC001, 0xE897, 0xE897, {0x55, 0xE4, 0x9E, 0x47, 0x00, 0x00, 0x00, 0x00}};
static const GUID CLSID_RecTap = {0x6b1e0a51, 0x2f4c, 0x4d8e, {0x9a, 0x51, 0x72, 0x65, 0x63, 0x63, 0x61, 0x70}};

struct IXapo : IUnknown {   // vtable order of IXAPO
    virtual HRESULT STDMETHODCALLTYPE GetRegistrationProperties(XapoRegProps** pp) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsInputFormatSupported(const WaveFmt* out, const WaveFmt* req,
                                                             WaveFmt** sup) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsOutputFormatSupported(const WaveFmt* in, const WaveFmt* req,
                                                              WaveFmt** sup) = 0;
    virtual HRESULT STDMETHODCALLTYPE Initialize(const void* data, UINT32 size) = 0;
    virtual void STDMETHODCALLTYPE Reset() = 0;
    virtual HRESULT STDMETHODCALLTYPE LockForProcess(UINT32 nin, const XapoLockParams* in, UINT32 nout,
                                                     const XapoLockParams* out) = 0;
    virtual void STDMETHODCALLTYPE UnlockForProcess() = 0;
    virtual void STDMETHODCALLTYPE Process(UINT32 nin, const XapoProcParams* in, UINT32 nout, XapoProcParams* out,
                                           BOOL enabled) = 0;
    virtual UINT32 STDMETHODCALLTYPE CalcInputFrames(UINT32 n) = 0;
    virtual UINT32 STDMETHODCALLTYPE CalcOutputFrames(UINT32 n) = 0;
};

struct Tap : IXapo {
    volatile LONG refs = 1;
    UINT32 ch = 2, rate = 48000;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, IID_IXAPO_27)) {
            *out = static_cast<IXapo*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&refs);
        if (!r) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE GetRegistrationProperties(XapoRegProps** pp) override {
        if (!pp) return E_POINTER;
        XapoRegProps* p = (XapoRegProps*)CoTaskMemAlloc(sizeof(XapoRegProps));
        if (!p) return E_OUTOFMEMORY;
        memset(p, 0, sizeof *p);
        p->clsid = CLSID_RecTap;
        wcscpy_s(p->FriendlyName, L"reccap tap");
        wcscpy_s(p->CopyrightInfo, L"GPL-3.0-or-later");
        p->MajorVersion = 1;
        p->Flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x20;   // channels/rate/bits/buffer count must match, in place required
        p->MinInputBufferCount = p->MaxInputBufferCount = p->MinOutputBufferCount = p->MaxOutputBufferCount = 1;
        *pp = p;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsInputFormatSupported(const WaveFmt*, const WaveFmt*, WaveFmt** sup) override {
        if (sup) *sup = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsOutputFormatSupported(const WaveFmt*, const WaveFmt*, WaveFmt** sup) override {
        if (sup) *sup = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(const void*, UINT32) override { return S_OK; }
    void STDMETHODCALLTYPE Reset() override {}
    HRESULT STDMETHODCALLTYPE LockForProcess(UINT32 nin, const XapoLockParams* in, UINT32, const XapoLockParams*) override {
        if (nin && in && in[0].pFormat) {
            ch = in[0].pFormat->nChannels;
            rate = in[0].pFormat->nSamplesPerSec;
            InterlockedExchange(&g_aud_ch, (LONG)ch);
            InterlockedExchange(&g_aud_rate, (LONG)rate);
            say("audio tap locked: %u ch, %u Hz, %u bits, tag 0x%x, max %u frames", ch, rate,
                in[0].pFormat->wBitsPerSample, in[0].pFormat->wFormatTag, in[0].MaxFrameCount);
        }
        return S_OK;
    }
    void STDMETHODCALLTYPE UnlockForProcess() override {}
    void STDMETHODCALLTYPE Process(UINT32 nin, const XapoProcParams* in, UINT32 nout, XapoProcParams* out,
                                   BOOL) override {
        if (!nin || !in) return;
        InterlockedIncrement(&g_tap_calls);
        UINT32 frames = in[0].ValidFrameCount, n = frames * ch;
        float* buf = (float*)in[0].pBuffer;
        if (g_active && (g_flags & REC_A) && g_ring) {
            if (!g_aud_first_set) {
                g_aud_first_ms = now_ms(g_t0);
                InterlockedExchange(&g_aud_first_set, 1);
            }
            ring_push(in[0].BufferFlags == 1 ? buf : nullptr, n);
            SetEvent(g_wake);
        }
        if (buf && n) memset(buf, 0, n * sizeof(float));   // the tap is the mute
        if (nout && out) {
            out[0].BufferFlags = 0;   // silent
            out[0].ValidFrameCount = frames;
        }
    }
    UINT32 STDMETHODCALLTYPE CalcInputFrames(UINT32 n) override { return n; }
    UINT32 STDMETHODCALLTYPE CalcOutputFrames(UINT32 n) override { return n; }
};

// XAudio2 2.7 voice ABI: IXAudio2Voice slots GetVoiceDetails 0, SetEffectChain 2, ..., SetVolume 12
#pragma pack(push, 1)
struct VoiceDetails27 { UINT32 CreationFlags, InputChannels, InputSampleRate; };
struct EffectDesc { IUnknown* pEffect; BOOL InitialState; UINT32 OutputChannels; };
struct EffectChain { UINT32 EffectCount; EffectDesc* pEffectDescriptors; };
#pragma pack(pop)
typedef void(STDMETHODCALLTYPE* GetDetails_t)(void*, VoiceDetails27*);
typedef HRESULT(STDMETHODCALLTYPE* SetChain_t)(void*, const EffectChain*);
static SetChain_t g_set_chain;
static void* g_master;
static Tap* g_tap;

static HRESULT STDMETHODCALLTYPE set_chain(void* voice, const EffectChain* chain) {
    if (voice != g_master || !g_tap) return g_set_chain(voice, chain);
    // the game's own chain on the mastering voice: keep it, ours goes last (it sees the final mix, then mutes)
    UINT32 n = chain ? chain->EffectCount : 0;
    EffectDesc d[16];
    UINT32 k = 0;
    for (; k < n && k < 15; ++k) d[k] = chain->pEffectDescriptors[k];
    VoiceDetails27 vd = {};
    ((GetDetails_t)(*(void***)voice)[0])(voice, &vd);
    d[k].pEffect = static_cast<IXapo*>(g_tap);
    d[k].InitialState = TRUE;
    d[k].OutputChannels = k ? d[k - 1].OutputChannels : vd.InputChannels;
    EffectChain c = {k + 1, d};
    HRESULT hr = g_set_chain(voice, &c);
    say("game set the mastering voice's effect chain (%u effects): ours appended -> hr 0x%08lx", n, (unsigned long)hr);
    return hr;
}

// mute.h calls this right after the game created its mastering voice; true = tap attached (it mutes)
static bool attach_mastering(void* voice) {
    char v[8];
    if (!GetEnvironmentVariableA("REC_AUDIO", v, sizeof v) || v[0] != '1' || !voice) return false;
    if (!g_ring) g_ring = (float*)VirtualAlloc(nullptr, RING * sizeof(float), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_wake) g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    VoiceDetails27 vd = {};
    void** vt = *(void***)voice;
    ((GetDetails_t)vt[0])(voice, &vd);
    g_tap = new Tap();
    g_tap->ch = vd.InputChannels;
    g_tap->rate = vd.InputSampleRate;
    g_master = voice;
    EffectDesc d = {static_cast<IXapo*>(g_tap), TRUE, vd.InputChannels};
    EffectChain c = {1, &d};
    HRESULT hr = ((SetChain_t)vt[2])(voice, &c);
    say("audio tap on the mastering voice (%u ch, %u Hz): SetEffectChain hr 0x%08lx", vd.InputChannels,
        vd.InputSampleRate, (unsigned long)hr);
    if (FAILED(hr)) return false;
    DWORD old;
    VirtualProtect(&vt[2], sizeof(void*), PAGE_READWRITE, &old);
    if (!g_set_chain) g_set_chain = (SetChain_t)vt[2];
    vt[2] = (void*)set_chain;
    VirtualProtect(&vt[2], sizeof(void*), old, &old);
    InterlockedExchange(&g_aud_ch, (LONG)vd.InputChannels);
    InterlockedExchange(&g_aud_rate, (LONG)vd.InputSampleRate);
    InterlockedExchange(&g_tap_attached, 1);
    return true;
}
static bool tap_mutes() { return g_tap_attached != 0; }

// ---- video: render thread -> writer --------------------------------------------------------------------------
struct Frame { unsigned char* rgb; double ms; LONG present; };
enum { QCAP = 12, NSTAGE = 4 };
static Frame g_q[QCAP];
static volatile LONG g_qw, g_qr;         // frames queued / taken
static volatile LONG g_vid_w, g_vid_h, g_vid_dropped, g_vid_frames;
static double* g_present_ms;             // Present times while recording
static volatile LONG g_npresent;
enum { MAXPRESENT = 1 << 17 };

struct Stage { ID3D11Texture2D* tex; bool busy; double ms; LONG present, at; };
struct VidState {
    LONG session = -1;
    ID3D11Device* dv = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* resolved = nullptr;
    Stage st[NSTAGE] = {};
    D3D11_TEXTURE2D_DESC td = {};
    int lay = 0;
    double next_ms = 0;
    LONG presents = 0;
    bool broken = false;
};
static VidState g_vs;

static int fmt_layout(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return 1;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return 2;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: return 3;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 4;
    default: return 0;
    }
}
static DXGI_FORMAT fmt_typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}
static float h2f(unsigned short v) {
    unsigned s = (v >> 15) & 1, e = (v >> 10) & 31, m = v & 1023, bits;
    if (!e) { if (!m) bits = s << 31; else { e = 127 - 15 + 1; while (!(m & 1024)) { m <<= 1; --e; } m &= 1023; bits = (s << 31) | (e << 23) | (m << 13); } }
    else if (e == 31) bits = (s << 31) | 0x7f800000 | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static void px(int lay, const unsigned char* row, unsigned x, unsigned* r, unsigned* g, unsigned* b) {
    switch (lay) {
    case 1: *r += row[4 * x]; *g += row[4 * x + 1]; *b += row[4 * x + 2]; break;
    case 2: *r += row[4 * x + 2]; *g += row[4 * x + 1]; *b += row[4 * x]; break;
    case 3: { unsigned v; memcpy(&v, row + 4 * x, 4); *r += (v & 1023) >> 2; *g += ((v >> 10) & 1023) >> 2; *b += ((v >> 20) & 1023) >> 2; break; }
    default: {
        const unsigned short* h = (const unsigned short*)(row + 8 * x);
        float c[3] = {h2f(h[0]), h2f(h[1]), h2f(h[2])};
        unsigned o[3];
        for (int i = 0; i < 3; ++i) o[i] = c[i] <= 0 ? 0 : c[i] >= 1 ? 255 : (unsigned)(c[i] * 255.0f + 0.5f);
        *r += o[0]; *g += o[1]; *b += o[2];
    }
    }
}

static void vs_release(VidState& s) {
    for (int i = 0; i < NSTAGE; ++i) {
        if (s.st[i].tex) s.st[i].tex->Release();
        s.st[i] = Stage{};
    }
    if (s.resolved) s.resolved->Release();
    if (s.ctx) s.ctx->Release();
    if (s.dv) s.dv->Release();
    s.resolved = nullptr; s.ctx = nullptr; s.dv = nullptr;
}

// map one staged copy, downscale, queue it
static void vs_drain(VidState& s, Stage& g) {
    D3D11_MAPPED_SUBRESOURCE m;
    g.busy = false;
    if (FAILED(s.ctx->Map(g.tex, 0, D3D11_MAP_READ, 0, &m))) { InterlockedIncrement(&g_vid_dropped); return; }
    unsigned sc = (unsigned)g_scale, ow = s.td.Width / sc, oh = s.td.Height / sc;
    LONG qw = g_qw;
    if (qw - g_qr >= QCAP) { s.ctx->Unmap(g.tex, 0); InterlockedIncrement(&g_vid_dropped); return; }
    unsigned char* o = (unsigned char*)malloc((size_t)ow * oh * 3);
    if (o) {
        for (unsigned y = 0; y < oh; ++y)
            for (unsigned x = 0; x < ow; ++x) {
                unsigned r = 0, gg = 0, b = 0;
                for (unsigned dy = 0; dy < sc; ++dy) {
                    const unsigned char* row = (const unsigned char*)m.pData + (size_t)(y * sc + dy) * m.RowPitch;
                    for (unsigned dx = 0; dx < sc; ++dx) px(s.lay, row, x * sc + dx, &r, &gg, &b);
                }
                unsigned char* p = o + ((size_t)y * ow + x) * 3;
                unsigned d = sc * sc;
                p[0] = (unsigned char)(r / d); p[1] = (unsigned char)(gg / d); p[2] = (unsigned char)(b / d);
            }
    }
    s.ctx->Unmap(g.tex, 0);
    if (!o) { InterlockedIncrement(&g_vid_dropped); return; }
    Frame& f = g_q[qw % QCAP];
    f.rgb = o; f.ms = g.ms; f.present = g.present;
    MemoryBarrier();
    InterlockedIncrement(&g_qw);
    SetEvent(g_wake);
}

static bool vs_setup(VidState& s, IDXGISwapChain* sc, ID3D11Texture2D* bb) {
    bb->GetDesc(&s.td);
    s.lay = fmt_layout(s.td.Format);
    if (!s.lay) { say("video: unsupported back-buffer format %d", (int)s.td.Format); return false; }
    bb->GetDevice(&s.dv);
    if (!s.dv) return false;
    s.dv->GetImmediateContext(&s.ctx);
    D3D11_TEXTURE2D_DESC d = s.td;
    d.SampleDesc.Count = 1; d.SampleDesc.Quality = 0; d.MipLevels = 1; d.ArraySize = 1; d.MiscFlags = 0;
    if (s.td.SampleDesc.Count > 1) {
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = 0; d.CPUAccessFlags = 0; d.Format = fmt_typed(s.td.Format);
        if (FAILED(s.dv->CreateTexture2D(&d, nullptr, &s.resolved))) return false;
    }
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (s.resolved) d.Format = fmt_typed(s.td.Format);
    for (int i = 0; i < NSTAGE; ++i)
        if (FAILED(s.dv->CreateTexture2D(&d, nullptr, &s.st[i].tex))) return false;
    InterlockedExchange(&g_vid_w, (LONG)(s.td.Width / g_scale));
    InterlockedExchange(&g_vid_h, (LONG)(s.td.Height / g_scale));
    say("video: %ux%u fmt=%d samples=%u -> %ldx%ld @ %d fps", s.td.Width, s.td.Height, (int)s.td.Format,
        s.td.SampleDesc.Count, g_vid_w, g_vid_h, g_fps);
    (void)sc;
    return true;
}

// Call from the Present hook, before the real Present (d3dshot::on_present does).
static void on_present(IDXGISwapChain* sc) {
    VidState& s = g_vs;
    bool active = g_active != 0;
    if (!active) {
        if (s.dv) {   // stopped: flush what is staged, let go of the textures
            for (int i = 0; i < NSTAGE; ++i)
                if (s.st[i].busy) vs_drain(s, s.st[i]);
            vs_release(s);
        }
        return;
    }
    double ms = now_ms(g_t0);
    LONG np = g_npresent;
    if (g_present_ms && np < MAXPRESENT) { g_present_ms[np] = ms; g_npresent = np + 1; }
    if (!(g_flags & REC_V) || !sc) return;
    if (s.session != g_session) {   // a new recording
        vs_release(s);
        s = VidState{};
        s.session = g_session;
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb || !vs_setup(s, sc, bb)) {
            say("video: setup failed; recording sound only");
            s.broken = true;
        }
        if (bb) bb->Release();
    }
    if (s.broken) return;
    ++s.presents;
    for (int i = 0; i < NSTAGE; ++i)   // copies made at least two Presents ago are ready
        if (s.st[i].busy && s.presents - s.st[i].at >= 2) vs_drain(s, s.st[i]);
    if (ms < s.next_ms) return;
    s.next_ms = (s.next_ms == 0 ? ms : s.next_ms) + 1000.0 / g_fps;
    if (s.next_ms < ms) s.next_ms = ms + 1000.0 / g_fps;   // fell behind: no burst
    int k = -1;
    for (int i = 0; i < NSTAGE; ++i)
        if (!s.st[i].busy) { k = i; break; }
    if (k < 0) { InterlockedIncrement(&g_vid_dropped); return; }
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    if (td.Width != s.td.Width || td.Height != s.td.Height || td.Format != s.td.Format) {
        say("video: back buffer changed to %ux%u fmt=%d; video stops", td.Width, td.Height, (int)td.Format);
        s.broken = true;
        bb->Release();
        return;
    }
    if (s.resolved) {
        s.ctx->ResolveSubresource(s.resolved, 0, bb, 0, fmt_typed(s.td.Format));
        s.ctx->CopyResource(s.st[k].tex, s.resolved);
    } else {
        s.ctx->CopyResource(s.st[k].tex, bb);
    }
    bb->Release();
    s.st[k].busy = true;
    s.st[k].ms = ms;
    s.st[k].present = np;
    s.st[k].at = s.presents;
}

// ---- writer thread -------------------------------------------------------------------------------------------
static FILE* g_frgb, * g_fvid, * g_fwav;
static unsigned long long g_wav_bytes;
static double g_aud_peak, g_aud_sumsq;
static unsigned long long g_aud_n;

static void wav_header(FILE* f, unsigned ch, unsigned rate, unsigned long long bytes) {
    unsigned d = bytes > 0xfffffff0ull ? 0xfffffff0u : (unsigned)bytes;
    unsigned char h[44];
    memcpy(h, "RIFF", 4); unsigned v = 36 + d; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    unsigned short s = 3; memcpy(h + 20, &s, 2);   // WAVE_FORMAT_IEEE_FLOAT
    s = (unsigned short)ch; memcpy(h + 22, &s, 2);
    memcpy(h + 24, &rate, 4); v = rate * ch * 4; memcpy(h + 28, &v, 4);
    s = (unsigned short)(ch * 4); memcpy(h + 32, &s, 2); s = 32; memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &d, 4);
    long long pos = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
    _fseeki64(f, pos < 44 ? 44 : pos, SEEK_SET);
}

static void drain_once() {
    while (g_qr < g_qw) {   // video frames
        Frame& f = g_q[g_qr % QCAP];
        MemoryBarrier();
        if (g_frgb && f.rgb) fwrite(f.rgb, 1, (size_t)g_vid_w * g_vid_h * 3, g_frgb);
        if (g_fvid) fprintf(g_fvid, "%ld %.1f %ld\n", g_vid_frames, f.ms, f.present);
        InterlockedIncrement(&g_vid_frames);
        free(f.rgb);
        f.rgb = nullptr;
        InterlockedIncrement(&g_qr);
    }
    LONG64 w = g_ring_w, r = g_ring_r;   // audio
    if (w > r && g_ring) {
        if (!g_fwav && g_aud_ch) {
            char p[MAX_PATH + 16];
            _snprintf_s(p, _TRUNCATE, "%s.wav", g_path);
            fopen_s(&g_fwav, p, "wb");
            if (g_fwav) wav_header(g_fwav, (unsigned)g_aud_ch, (unsigned)g_aud_rate, 0);
        }
        static float tmp[8192];
        while (r < w) {
            LONG64 n = w - r;
            if (n > 8192) n = 8192;
            for (LONG64 i = 0; i < n; ++i) {
                float v = g_ring[(r + i) & (RING - 1)];
                tmp[i] = v;
                double a = v < 0 ? -v : v;
                if (a > g_aud_peak) g_aud_peak = a;
                g_aud_sumsq += (double)v * v;
            }
            g_aud_n += (unsigned long long)n;
            if (g_fwav) fwrite(tmp, sizeof(float), (size_t)n, g_fwav);
            g_wav_bytes += (unsigned long long)n * 4;
            r += n;
        }
        MemoryBarrier();
        g_ring_r = r;
    }
}

static DWORD WINAPI writer_thread(void*) {
    ULONGLONG last_hdr = GetTickCount64();
    while (!g_writer_quit) {
        WaitForSingleObject(g_wake, 50);
        AcquireSRWLockExclusive(&g_lock);
        drain_once();
        if (g_fwav && GetTickCount64() - last_hdr > 1000) {
            wav_header(g_fwav, (unsigned)g_aud_ch, (unsigned)g_aud_rate, g_wav_bytes);
            fflush(g_fwav);
            if (g_fvid) fflush(g_fvid);
            last_hdr = GetTickCount64();
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    return 0;
}

// ---- control (the input script's thread) ---------------------------------------------------------------------
static void stop();
static bool start(const char* path, int fps, int scale, int flags) {
    if (g_active) stop();
    AcquireSRWLockExclusive(&g_lock);
    strncpy_s(g_path, path, _TRUNCATE);
    g_fps = fps > 0 && fps <= 60 ? fps : 15;
    g_scale = scale >= 1 && scale <= 8 ? scale : 2;
    g_flags = flags ? flags : (REC_V | REC_A);
    char p[MAX_PATH + 16];
    if (g_flags & REC_V) {
        _snprintf_s(p, _TRUNCATE, "%s.rgb", g_path);
        fopen_s(&g_frgb, p, "wb");
        _snprintf_s(p, _TRUNCATE, "%s.vid.txt", g_path);
        fopen_s(&g_fvid, p, "w");
    }
    if (!g_present_ms) g_present_ms = (double*)malloc(MAXPRESENT * sizeof(double));
    g_npresent = 0;
    g_vid_frames = g_vid_dropped = 0;
    g_vid_w = g_vid_h = 0;
    g_wav_bytes = 0; g_aud_peak = 0; g_aud_sumsq = 0; g_aud_n = 0; g_aud_lost = 0; g_aud_first_set = 0;
    g_ring_r = g_ring_w;
    if (!g_wake) g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!g_writer) g_writer = CreateThread(nullptr, 0, writer_thread, nullptr, 0, nullptr);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    g_t0 = c.QuadPart;
    InterlockedIncrement(&g_session);
    InterlockedExchange(&g_active, 1);
    ReleaseSRWLockExclusive(&g_lock);
    say("start %s: fps %d scale %d%s%s; audio tap %s", g_path, g_fps, g_scale, (g_flags & REC_V) ? " video" : "",
        (g_flags & REC_A) ? " sound" : "", g_tap_attached ? "attached" : "NOT attached (REC_AUDIO=1 + mute needed)");
    return true;
}

static void stop() {
    if (!InterlockedExchange(&g_active, 0)) return;
    double ms = now_ms(g_t0);
    Sleep(250);   // the render thread flushes its staged copies at the next Present (none come when frozen)
    AcquireSRWLockExclusive(&g_lock);
    drain_once();
    char p[MAX_PATH + 16];
    if (g_fvid) {
        long pos = ftell(g_fvid);
        (void)pos;
        fclose(g_fvid);
        g_fvid = nullptr;
        // header line at the top: rewrite the file with it (small)
        _snprintf_s(p, _TRUNCATE, "%s.vid.txt", g_path);
        FILE* f = nullptr;
        fopen_s(&f, p, "rb");
        char* body = nullptr;
        long n = 0;
        if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); body = (char*)malloc(n + 1); if (body) n = (long)fread(body, 1, n, f); fclose(f); }
        fopen_s(&f, p, "wb");
        if (f) { fprintf(f, "%ld %ld %d %d\n", g_vid_w, g_vid_h, g_fps, g_scale); if (body) fwrite(body, 1, n, f); fclose(f); }
        free(body);
    }
    if (g_frgb) { fclose(g_frgb); g_frgb = nullptr; }
    if (g_fwav) { wav_header(g_fwav, (unsigned)g_aud_ch, (unsigned)g_aud_rate, g_wav_bytes); fclose(g_fwav); g_fwav = nullptr; }
    _snprintf_s(p, _TRUNCATE, "%s.present.txt", g_path);
    FILE* f = nullptr;
    fopen_s(&f, p, "w");
    LONG np = g_npresent;
    if (f) { for (LONG i = 0; i < np && g_present_ms; ++i) fprintf(f, "%.2f\n", g_present_ms[i]); fclose(f); }
    _snprintf_s(p, _TRUNCATE, "%s.aud.txt", g_path);
    fopen_s(&f, p, "w");
    if (f) { fprintf(f, "%ld %ld %.1f\n", g_aud_rate, g_aud_ch, g_aud_first_set ? g_aud_first_ms : -1.0); fclose(f); }
    double rms = g_aud_n ? sqrt(g_aud_sumsq / (double)g_aud_n) : 0.0;
    ReleaseSRWLockExclusive(&g_lock);
    say("stop %s after %.0f ms: %ld frames (%ld dropped) %ldx%ld, %ld presents, audio %.1f s %ld ch %ld Hz peak %.3f "
        "rms %.4f lost %ld, tap calls %ld", g_path, ms, g_vid_frames, g_vid_dropped, g_vid_w, g_vid_h, np,
        g_aud_ch && g_aud_rate ? (double)g_aud_n / g_aud_ch / g_aud_rate : 0.0, g_aud_ch, g_aud_rate, g_aud_peak, rms,
        g_aud_lost, g_tap_calls);
}

}  // namespace reccap
