// d3dtrace.h -- BOOT_D3DTRACE=<n>: wrap the game's D3D11 immediate context and swap chain (vtable patches after
// D3D11CreateDeviceAndSwapChain) and log, per Present, what the frame did: draw calls, draws with a null pixel or
// vertex shader, render-target binds (count / first RTV / DSV), the last viewport, clears (and their colour), and
// Present's result. Frames 1..n are logged, then every 60th. For "the window stays black" hunts: zero draws, null
// shaders, a 0x0 viewport or no RTV bound to the back buffer each show up directly.
#pragma once
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iat.h"
#include <intrin.h>   // _ReturnAddress
#include "d3dshot.h"   // screenshots: while this tracer owns Present, its hook calls d3dshot::on_present()

namespace d3dtrace {
// vtable slots (d3d11.h / dxgi.h declaration order; IUnknown 0-2, ID3D11DeviceChild 3-6)
enum { PSSetShaderResources = 8, Map = 14, Unmap = 15, PSSetShader = 9, VSSetShader = 11, DrawIndexed = 12, Draw = 13, DrawIndexedInstanced = 20,
       DrawInstanced = 21, OMSetRenderTargets = 33, RSSetViewports = 44, ClearRenderTargetView = 50, ClearDepthStencilView = 53,
       Present = 8 /* IDXGISwapChain: IUnknown 0-2, IDXGIObject 3-6, GetDevice 7 */ };
static int g_limit;
static volatile LONG g_frame;
static FILE* g_log = stderr;            // the boot host logs to stderr; the retail capture proxy to a file
static char g_prefix[260] = "d3d_";     // frame BMP path prefix ("<prefix>frame<N>.bmp")
// detail frames (BOOT_D3DFRAME / proxy d3dframes): comma list of N or A-B/K (every K-th frame from A to B)
struct FrameRange { LONG a, b, k; };
static FrameRange g_ranges[32];
static int g_nranges;
static volatile LONG g_dyn_detail = -1;   // the frame a `shot d3d_<name>` turned into a detail frame
static bool g_lite;                       // spec suffix L ("4L"): detail draws without the SRV readback / hash
static bool is_detail(LONG f) {
    if (f == g_dyn_detail) return true;
    for (int i = 0; i < g_nranges; ++i)
        if (f >= g_ranges[i].a && f <= g_ranges[i].b && (f - g_ranges[i].a) % g_ranges[i].k == 0) return true;
    return false;
}
static void parse_frames(const char* s) {
    g_nranges = 0;
    while (s && *s && g_nranges < 32) {
        char* e;
        LONG a = strtol(s, &e, 10), b = a, k = 1;
        if (*e == '-') { b = strtol(e + 1, &e, 10); if (*e == '/') k = strtol(e + 1, &e, 10); }
        if (k < 1) k = 1;
        g_ranges[g_nranges++] = {a, b, k};
        s = *e == ',' ? e + 1 : nullptr;
    }
}
struct Stats { LONG draws, nullPs, nullVs, rtBinds, rtNull, clears, srvSets, srvNull, maps, mapFail, nzBytes; float vw, vh; void* rtv; void* dsv; float clr[4]; };
static Stats g_s;
static bool g_ps, g_vs;
static void* g_orig[64];
static void* g_origPresent;
static ID3D11DeviceContext* g_ctx;
static IDXGISwapChain* g_sc;
static const unsigned char* g_lastMap;
static void patch(void** vt, int slot, void* to, void** orig);
static void repatch(ID3D11DeviceContext* c);

typedef void (STDMETHODCALLTYPE* PSSetSRV_t)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
static void STDMETHODCALLTYPE h_PSSetSRV(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v) {
    repatch(c);
    InterlockedIncrement(&g_s.srvSets);
    if (!n || !v || !v[0]) InterlockedIncrement(&g_s.srvNull);
    ((PSSetSRV_t)g_orig[PSSetShaderResources])(c, start, n, v);
}
typedef HRESULT (STDMETHODCALLTYPE* Map_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
static HRESULT STDMETHODCALLTYPE h_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT fl, D3D11_MAPPED_SUBRESOURCE* m) {
    repatch(c);
    HRESULT hr = ((Map_t)g_orig[Map])(c, r, sub, t, fl, m);
    InterlockedIncrement(&g_s.maps);
    if (FAILED(hr)) InterlockedIncrement(&g_s.mapFail);
    else if (m) {   // only textures: a mapped buffer can end before 4 KB, right at a page boundary
        D3D11_RESOURCE_DIMENSION dim;
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D && m->DepthPitch >= 4096) g_lastMap = (const unsigned char*)m->pData;
    }
    return hr;
}
typedef void (STDMETHODCALLTYPE* Unmap_t)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
static void STDMETHODCALLTYPE h_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    repatch(c);
    if (g_lastMap) {
        LONG nz = 0;
        for (int i = 0; i < 4096; ++i) nz += g_lastMap[i] != 0;
        InterlockedExchangeAdd(&g_s.nzBytes, nz);
        g_lastMap = nullptr;
    }
    ((Unmap_t)g_orig[Unmap])(c, r, sub);
}
typedef void (STDMETHODCALLTYPE* PSSetShader_t)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
static void STDMETHODCALLTYPE h_PSSetShader(ID3D11DeviceContext* c, ID3D11PixelShader* s, ID3D11ClassInstance* const* ci, UINT n) {
    repatch(c);
    g_ps = s != nullptr;
    ((PSSetShader_t)g_orig[PSSetShader])(c, s, ci, n);
}
typedef void (STDMETHODCALLTYPE* VSSetShader_t)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
static void STDMETHODCALLTYPE h_VSSetShader(ID3D11DeviceContext* c, ID3D11VertexShader* s, ID3D11ClassInstance* const* ci, UINT n) {
    repatch(c);
    g_vs = s != nullptr;
    ((VSSetShader_t)g_orig[VSSetShader])(c, s, ci, n);
}
// the call stack (as rvas of this image) of the first few draws and Presents: who draws on frame 1, who presents
static void print_stack_rvas(const char* what) {
    void* fr[12];
    USHORT n = CaptureStackBackTrace(1, 12, fr, nullptr);
    ULONG_PTR base = (ULONG_PTR)GetModuleHandleA(nullptr);
    fprintf(g_log, "d3d: %s stack:", what);
    for (USHORT i = 0; i < n; ++i) {
        ULONG_PTR a = (ULONG_PTR)fr[i];
        if (a > base && a - base < 0x10000000) fprintf(g_log, " %llx", (unsigned long long)(a - base));
        else fprintf(g_log, " ext");
    }
    fprintf(g_log, "\n");
    fflush(g_log);
}
static volatile LONG g_stacks;
static volatile LONG g_totalDraws, g_totalCalls;
static __forceinline void count_draw() {
    InterlockedIncrement(&g_totalDraws);
    if (g_stacks < 4 && InterlockedIncrement(&g_stacks) <= 4) print_stack_rvas("draw");
    InterlockedIncrement(&g_s.draws);
    if (!g_ps) InterlockedIncrement(&g_s.nullPs);
    if (!g_vs) InterlockedIncrement(&g_s.nullVs);
}
typedef void (STDMETHODCALLTYPE* DrawIndexed_t)(ID3D11DeviceContext*, UINT, UINT, INT);
// ID3D11Device::CreateRasterizerState (device vtable slot 22): log each description and its caller
typedef HRESULT (STDMETHODCALLTYPE* CreateRS_t)(ID3D11Device*, const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**);
static CreateRS_t g_origCreateRS;
static HRESULT STDMETHODCALLTYPE h_CreateRS(ID3D11Device* dv, const D3D11_RASTERIZER_DESC* d, ID3D11RasterizerState** out) {
    static LONG n;
    if (InterlockedIncrement(&n) <= 12 && d) {
        fprintf(g_log, "d3d: CreateRasterizerState fill=%d cull=%d frontCCW=%d depthBias=%d clip=%d scissor=%d ms=%d aa=%d ",
                d->FillMode, d->CullMode, d->FrontCounterClockwise, d->DepthBias, d->DepthClipEnable, d->ScissorEnable,
                d->MultisampleEnable, d->AntialiasedLineEnable);
        print_stack_rvas("createRS");
    }
    return g_origCreateRS(dv, d, out);
}
// ID3D11Device::CreateBuffer (device vtable slot 3): dump the initial data of small vertex buffers (screen quads)
typedef HRESULT (STDMETHODCALLTYPE* CreateBuf_t)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
static CreateBuf_t g_origCreateBuf;
static HRESULT STDMETHODCALLTYPE h_CreateBuf(ID3D11Device* dv, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    static LONG n;
    if (d && (d->BindFlags & D3D11_BIND_VERTEX_BUFFER) && d->ByteWidth <= 256 && init && init->pSysMem &&
        InterlockedIncrement(&n) <= 6) {
        const unsigned char* p = (const unsigned char*)init->pSysMem;
        fprintf(g_log, "d3d: CreateBuffer VB bytes=%u stride=%u data:", d->ByteWidth, d->StructureByteStride);
        for (unsigned i = 0; i < d->ByteWidth && i < 96; i += 4) fprintf(g_log, " %08x", *(const unsigned*)(p + i));
        fprintf(g_log, "\n");
        print_stack_rvas("createVB");
    }
    HRESULT hr = g_origCreateBuf(dv, d, init, out);
    static LONG nfail, nib;
    if (FAILED(hr) && InterlockedIncrement(&nfail) <= 8) {
        fprintf(g_log, "d3d: CreateBuffer FAILED hr=0x%08lx bytes=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x stride=%u init=%p ",
                hr, d ? d->ByteWidth : 0, d ? d->Usage : 0, d ? d->BindFlags : 0, d ? d->CPUAccessFlags : 0,
                d ? d->MiscFlags : 0, d ? d->StructureByteStride : 0, init ? init->pSysMem : nullptr);
        print_stack_rvas("createbuf-fail");
    } else if (d && (d->BindFlags & D3D11_BIND_INDEX_BUFFER) && InterlockedIncrement(&nib) <= 6) {
        fprintf(g_log, "d3d: CreateBuffer IB bytes=%u usage=%u init=%p -> %p ", d->ByteWidth, d->Usage,
                init ? init->pSysMem : nullptr, out ? (void*)*out : nullptr);
        print_stack_rvas("createIB");
    }
    return hr;
}
// ID3D11Device::CreateInputLayout (device vtable slot 11): log each element list and the created layout
typedef HRESULT (STDMETHODCALLTYPE* CreateIL_t)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T,
                                                ID3D11InputLayout**);
static CreateIL_t g_origCreateIL;
static HRESULT STDMETHODCALLTYPE h_CreateIL(ID3D11Device* dv, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* bc,
                                            SIZE_T bcLen, ID3D11InputLayout** out) {
    HRESULT hr = g_origCreateIL(dv, e, n, bc, bcLen, out);
    static LONG cnt;
    if (InterlockedIncrement(&cnt) <= 40) {
        fprintf(g_log, "d3d: CreateInputLayout hr=0x%08lx -> %p:", hr, out ? (void*)*out : nullptr);
        for (UINT i = 0; i < n; ++i)
            fprintf(g_log, " [%s%u fmt=%d slot=%u off=%u]", e[i].SemanticName, e[i].SemanticIndex, e[i].Format,
                    e[i].InputSlot, e[i].AlignedByteOffset);
        fprintf(g_log, "\n");
    }
    return hr;
}
// every other ID3D11Device::Create* (slots 4..23 minus the hooked 11/22): log FAILED calls with the caller -- a desc
// struct built from split locals (the sub_14100b770 / b530 / bac0 bug class) fails E_INVALIDARG silently otherwise.
// All of them take at most 6 pointer-size integer args, so one forwarding template covers them.
typedef HRESULT (STDMETHODCALLTYPE* Create6_t)(void*, void*, void*, void*, void*, void*);
static Create6_t g_origCreate[32];
static const char* const kCreateName[32] = {0, 0, 0, "Buffer", "Texture1D", "Texture2D", "Texture3D", "SRV", "UAV", "RTV",
    "DSV", "InputLayout", "VertexShader", "GeometryShader", "GeometryShaderWithSO", "PixelShader", "HullShader",
    "DomainShader", "ComputeShader", "ClassLinkage", "BlendState", "DepthStencilState", "RasterizerState", "SamplerState"};
template <int S>
static HRESULT STDMETHODCALLTYPE h_CreateAny(void* a, void* b, void* c, void* d, void* e, void* f) {
    HRESULT hr = g_origCreate[S](a, b, c, d, e, f);
    static LONG n;
    if (FAILED(hr) && InterlockedIncrement(&n) <= 6) {
        const unsigned* w = (const unsigned*)b;   // first dwords of the desc (or bytecode) argument
        fprintf(g_log, "d3d: Create%s FAILED hr=0x%08lx desc:", kCreateName[S], hr);
        for (int i = 0; w && i < 10; ++i) fprintf(g_log, " %08x", w[i]);
        fprintf(g_log, " ");
        print_stack_rvas("create-fail");
    }
    return hr;
}
template <int S>
static void hook_create(void** vt) { patch(vt, S, (void*)&h_CreateAny<S>, (void**)&g_origCreate[S]); }
static void install_create_fail_hooks(void** vt) {
    hook_create<4>(vt); hook_create<5>(vt); hook_create<6>(vt); hook_create<7>(vt); hook_create<8>(vt);
    hook_create<9>(vt); hook_create<10>(vt); hook_create<12>(vt); hook_create<13>(vt); hook_create<14>(vt);
    hook_create<15>(vt); hook_create<16>(vt); hook_create<17>(vt); hook_create<18>(vt); hook_create<20>(vt);
    hook_create<21>(vt); hook_create<23>(vt);
}
// one-shot pipeline state at the first draw of frame 5: blend (enable, factors, write mask), depth-stencil, raster,
// viewport and the first PS shader resource's format -- for "drawn and textured but the screen stays black"
static volatile LONG g_dumped;
static void dump_state(ID3D11DeviceContext* c, UINT idx) {
    ID3D11BlendState* bs = nullptr; FLOAT bf[4] = {0}; UINT smask = 0;
    c->OMGetBlendState(&bs, bf, &smask);
    if (bs) {
        D3D11_BLEND_DESC d; bs->GetDesc(&d);
        fprintf(g_log, "d3d: state blend enable=%d src=%d dst=%d op=%d srcA=%d dstA=%d writeMask=0x%x alphaToCov=%d "
                        "factor=(%.2f,%.2f,%.2f,%.2f) sampleMask=0x%x\n", d.RenderTarget[0].BlendEnable,
                d.RenderTarget[0].SrcBlend, d.RenderTarget[0].DestBlend, d.RenderTarget[0].BlendOp,
                d.RenderTarget[0].SrcBlendAlpha, d.RenderTarget[0].DestBlendAlpha,
                d.RenderTarget[0].RenderTargetWriteMask, d.AlphaToCoverageEnable, bf[0], bf[1], bf[2], bf[3], smask);
        bs->Release();
    } else fprintf(g_log, "d3d: state blend = default (null)\n");
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    if (ds) {
        D3D11_DEPTH_STENCIL_DESC d; ds->GetDesc(&d);
        fprintf(g_log, "d3d: state depth enable=%d write=%d func=%d stencil=%d ref=%u\n", d.DepthEnable,
                d.DepthWriteMask, d.DepthFunc, d.StencilEnable, ref);
        ds->Release();
    } else fprintf(g_log, "d3d: state depth = default (null: depth test LESS on)\n");
    ID3D11RasterizerState* rs = nullptr;
    c->RSGetState(&rs);
    if (rs) {
        D3D11_RASTERIZER_DESC d; rs->GetDesc(&d);
        fprintf(g_log, "d3d: state raster fill=%d cull=%d frontCCW=%d scissor=%d depthClip=%d\n", d.FillMode, d.CullMode,
                d.FrontCounterClockwise, d.ScissorEnable, d.DepthClipEnable);
        rs->Release();
    } else fprintf(g_log, "d3d: state raster = default (null)\n");
    UINT nvp = 1; D3D11_VIEWPORT vp = {};
    c->RSGetViewports(&nvp, &vp);
    fprintf(g_log, "d3d: state viewport %.0f,%.0f %.0fx%.0f depth %.2f..%.2f; indexCount=%u\n", vp.TopLeftX, vp.TopLeftY,
            vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth, idx);
    for (UINT slot = 0; slot < 3; ++slot) {   // PS constant buffers: read back via a staging copy
        ID3D11Buffer* cb = nullptr;
        c->PSGetConstantBuffers(slot, 1, &cb);
        if (!cb) { fprintf(g_log, "d3d: state ps cb%u = null\n", slot); continue; }
        D3D11_BUFFER_DESC bd; cb->GetDesc(&bd);
        ID3D11Device* dv = nullptr; c->GetDevice(&dv);
        D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        ID3D11Buffer* st = nullptr;
        if (dv && SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
            c->CopyResource(st, cb);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
                const float* f = (const float*)m.pData;
                fprintf(g_log, "d3d: state ps cb%u bytes=%u:", slot, bd.ByteWidth);
                for (UINT i = 0; i < bd.ByteWidth / 4 && i < 16; ++i) fprintf(g_log, " %.3f", f[i]);
                fprintf(g_log, "\n");
                ((Unmap_t)g_orig[Unmap])(c, st, 0);
            }
            st->Release();
        }
        if (dv) dv->Release();
        cb->Release();
    }
    ID3D11SamplerState* smp = nullptr;
    c->PSGetSamplers(0, 1, &smp);
    if (smp) {
        D3D11_SAMPLER_DESC d; smp->GetDesc(&d);
        fprintf(g_log, "d3d: state ps sampler0 filter=0x%x addr=%d,%d minLOD=%.1f maxLOD=%.1f\n", d.Filter, d.AddressU,
                d.AddressV, d.MinLOD, d.MaxLOD);
        smp->Release();
    } else fprintf(g_log, "d3d: state ps sampler0 = null (default)\n");
    ID3D11ShaderResourceView* srv = nullptr;
    c->PSGetShaderResources(0, 1, &srv);
    if (srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d; srv->GetDesc(&d);
        fprintf(g_log, "d3d: state ps srv0 format=%d dim=%d\n", d.Format, d.ViewDimension);
        ID3D11Resource* res = nullptr; srv->GetResource(&res);   // read the bound texture back: is it black?
        ID3D11Texture2D* tex = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
            D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
            ID3D11Device* dv = nullptr; c->GetDevice(&dv);
            D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
            ID3D11Texture2D* st = nullptr;
            if (dv && SUCCEEDED(dv->CreateTexture2D(&sd, nullptr, &st)) && st) {
                c->CopyResource(st, tex);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
                    long nz = 0, alpha0 = 0;
                    for (UINT y = 0; y < td.Height; ++y) {
                        const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                        for (UINT x = 0; x < td.Width; ++x) {
                            nz += (row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) != 0;
                            alpha0 += row[4 * x + 3] == 0;
                        }
                    }
                    fprintf(g_log, "d3d: state srv0 tex %ux%u mips=%u usage=%d cpu=0x%x: %ld non-black px, %ld alpha-0 px\n",
                            td.Width, td.Height, td.MipLevels, td.Usage, td.CPUAccessFlags, nz, alpha0);
                    ((Unmap_t)g_orig[Unmap])(c, st, 0);
                }
                st->Release();
            }
            if (dv) dv->Release();
            tex->Release();
        }
        if (res) res->Release();
        srv->Release();
    } else fprintf(g_log, "d3d: state ps srv0 = null\n");
    {   // input assembler: layout, VB0 binding, index buffer and its first indices, topology
        ID3D11InputLayout* il = nullptr; c->IAGetInputLayout(&il);
        ID3D11Buffer* vb = nullptr; UINT vstride = 0, voff = 0; c->IAGetVertexBuffers(0, 1, &vb, &vstride, &voff);
        ID3D11Buffer* ib = nullptr; DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN; UINT ioff = 0; c->IAGetIndexBuffer(&ib, &ifmt, &ioff);
        D3D11_PRIMITIVE_TOPOLOGY topo; c->IAGetPrimitiveTopology(&topo);
        D3D11_BUFFER_DESC vbd = {}, ibd = {};
        if (vb) vb->GetDesc(&vbd);
        if (ib) ib->GetDesc(&ibd);
        fprintf(g_log, "d3d: state ia layout=%p vb0=%p bytes=%u stride=%u off=%u | ib=%p bytes=%u fmt=%d off=%u | topo=%d\n",
                (void*)il, (void*)vb, vbd.ByteWidth, vstride, voff, (void*)ib, ibd.ByteWidth, ifmt, ioff, topo);
        ID3D11Device* dv = nullptr; c->GetDevice(&dv);
        ID3D11Buffer* bufs[2] = {vb, ib};
        for (int k = 0; k < 2; ++k) {
            ID3D11Buffer* b = bufs[k];
            if (!b || !dv) continue;
            D3D11_BUFFER_DESC sd; b->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
            ID3D11Buffer* st = nullptr;
            if (SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
                c->CopyResource(st, b);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
                    const unsigned char* p = (const unsigned char*)m.pData + (k ? ioff : voff);
                    fprintf(g_log, "d3d: state ia %s data:", k ? "ib" : "vb0");
                    UINT lim = sd.ByteWidth - (k ? ioff : voff);
                    for (UINT i = 0; i + 4 <= lim && i < (k ? 12u : 80u); i += 4) fprintf(g_log, " %08x", *(const unsigned*)(p + i));
                    fprintf(g_log, "\n");
                    ((Unmap_t)g_orig[Unmap])(c, st, 0);
                }
                st->Release();
            }
        }
        if (dv) dv->Release();
        if (il) il->Release();
        if (vb) vb->Release();
        if (ib) ib->Release();
    }
    ID3D11RenderTargetView* rtv = nullptr;   // is the draw going to the swapchain's back buffer?
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (rtv) {
        ID3D11Resource* rr = nullptr; rtv->GetResource(&rr);
        ID3D11Resource* bb = nullptr;
        if (g_sc) g_sc->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&bb);
        fprintf(g_log, "d3d: state rt0 resource=%p backbuffer=%p %s\n", (void*)rr, (void*)bb,
                rr == bb ? "(SAME)" : "(DIFFERENT)");
        if (bb) bb->Release();
        if (rr) rr->Release();
        rtv->Release();
    } else fprintf(g_log, "d3d: state rt0 = null\n");
    fflush(g_log);
}
// BOOT_D3DFRAME=<n>: log every draw of frame n (render target, shaders, viewport, srv0, blend mask, caller) -- for a
// frame that draws but presents black: which draws reach the back buffer and what they sample
static float half_to_float(unsigned short h) {
    unsigned s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    unsigned bits;
    if (e == 0) bits = s << 31;   // zero / denormal flushed
    else if (e == 31) bits = (s << 31) | 0x7f800000 | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f; memcpy(&f, &bits, 4); return f;
}
// read a 2D texture back (mip 0) and print non-zero / NaN pixel counts and the max RGB channel (RGBA8, RGBA16F, RGBA32F,
// R16F/R32F/RG16F); other formats just print their size
static void tex_stats(ID3D11DeviceContext* c, ID3D11Resource* res, const char* tag) {
    ID3D11Texture2D* tex = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) return;
    D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
    ID3D11Device* dv = nullptr; c->GetDevice(&dv);
    D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0; sd.MipLevels = 1; sd.ArraySize = 1;
    ID3D11Texture2D* st = nullptr;
    if (td.SampleDesc.Count == 1 && dv && SUCCEEDED(dv->CreateTexture2D(&sd, nullptr, &st)) && st) {
        c->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
            long nz = 0, nan = 0; float mx = 0;
            double sum[3] = {0, 0, 0};   // per-channel mean: max saturates at 1 on both sides, the mean does not
            double ctr[3] = {0, 0, 0};   // and of the 64x64 centre box (UINT wrap keeps the test to one compare)
            for (UINT y = 0; y < td.Height; ++y) {
                const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                for (UINT x = 0; x < td.Width; ++x) {
                    float v[3] = {0, 0, 0}; int ch = 0;
                    switch (td.Format) {
                    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM:
                        for (ch = 0; ch < 3; ++ch) v[ch] = row[4 * x + ch] / 255.0f; break;
                    case DXGI_FORMAT_R16G16B16A16_FLOAT:
                        for (ch = 0; ch < 3; ++ch) v[ch] = half_to_float(((const unsigned short*)row)[4 * x + ch]); break;
                    case DXGI_FORMAT_R32G32B32A32_FLOAT:
                        for (ch = 0; ch < 3; ++ch) v[ch] = ((const float*)row)[4 * x + ch]; break;
                    case DXGI_FORMAT_R16G16_FLOAT:
                        for (ch = 0; ch < 2; ++ch) v[ch] = half_to_float(((const unsigned short*)row)[2 * x + ch]); break;
                    case DXGI_FORMAT_R16_FLOAT: v[0] = half_to_float(((const unsigned short*)row)[x]); ch = 1; break;
                    case DXGI_FORMAT_R32_FLOAT: v[0] = ((const float*)row)[x]; ch = 1; break;
                    default: ch = 0;
                    }
                    bool any = false;
                    for (int k = 0; k < 3; ++k) {
                        if (v[k] != v[k]) { ++nan; any = false; break; }
                        if (v[k] != 0) any = true;
                        if (v[k] > mx) mx = v[k];
                        sum[k] += v[k];
                        if (x - td.Width / 2 + 32 < 64 && y - td.Height / 2 + 32 < 64) ctr[k] += v[k];
                    }
                    nz += any;
                }
            }
            // content hash (FNV-1a over the meaningful bytes of each row; block rows for BC formats): the same DDS
            // loaded by retail and by us hashes the same, render targets differ when their content does
            UINT bpb = 0, rows = td.Height;   // bytes per pixel, or per 4x4 block for BC formats
            switch (td.Format) {
            case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_UNORM: bpb = 8; break;
            case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC7_UNORM:
            case DXGI_FORMAT_BC7_UNORM_SRGB: bpb = 16; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R10G10B10A2_UNORM:
            case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R8G8_UNORM: bpb = td.Format == DXGI_FORMAT_R8G8_UNORM ? 2 : 4; break;
            case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: bpb = 8; break;
            case DXGI_FORMAT_R32G32B32A32_FLOAT: bpb = 16; break;
            case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R8G8_SNORM: bpb = 2; break;
            case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: bpb = 1; break;
            default: bpb = 0;
            }
            bool bc = td.Format >= DXGI_FORMAT_BC1_TYPELESS && td.Format <= DXGI_FORMAT_BC5_SNORM ||
                      td.Format >= DXGI_FORMAT_BC6H_TYPELESS && td.Format <= DXGI_FORMAT_BC7_UNORM_SRGB;
            UINT rowBytes = bc ? ((td.Width + 3) / 4) * bpb : td.Width * bpb;
            if (bc) rows = (td.Height + 3) / 4;
            unsigned long long h = 1469598103934665603ull;
            for (UINT y = 0; bpb && y < rows; ++y) {
                const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                for (UINT x = 0; x < rowBytes; ++x) { h ^= row[x]; h *= 1099511628211ull; }
            }
            double npx = (double)td.Width * td.Height;
            fprintf(g_log, "d3d:   %s %p %ux%u fmt=%d: %ld non-zero px, %ld NaN px, max %.4g mean %.4g,%.4g,%.4g "
                    "centre %.4g,%.4g,%.4g hash=%016llx\n", tag, (void*)res, td.Width, td.Height, td.Format, nz, nan,
                    mx, sum[0] / npx, sum[1] / npx, sum[2] / npx, ctr[0] / 4096, ctr[1] / 4096, ctr[2] / 4096,
                    bpb ? h : 0ull);
            // the channel-0 mean of the rows around the middle (H/2-2 .. H/2+1) and of the quarter rows: a horizontal
            // seam at the screen centre (2026-11-21 play-test sky seam) shows as a step between rows H/2-1 and H/2
            if (td.Height >= 8 && (td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || td.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                   td.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                   td.Format == DXGI_FORMAT_R32_FLOAT || td.Format == DXGI_FORMAT_R16_FLOAT)) {
                UINT ys[6] = {td.Height / 4, td.Height / 2 - 2, td.Height / 2 - 1, td.Height / 2, td.Height / 2 + 1, td.Height * 3 / 4};
                fprintf(g_log, "d3d:   %s rows", tag);
                for (int k = 0; k < 6; ++k) {
                    const unsigned char* row = (const unsigned char*)m.pData + (size_t)ys[k] * m.RowPitch;
                    double s = 0;
                    for (UINT x = 0; x < td.Width; ++x) {
                        switch (td.Format) {
                        case DXGI_FORMAT_R16G16B16A16_FLOAT: s += half_to_float(((const unsigned short*)row)[4 * x]); break;
                        case DXGI_FORMAT_R32_FLOAT: s += ((const float*)row)[x]; break;
                        case DXGI_FORMAT_R16_FLOAT: s += half_to_float(((const unsigned short*)row)[x]); break;
                        default: s += row[4 * x] / 255.0; break;
                        }
                    }
                    fprintf(g_log, " %u:%.5g", ys[k], s / td.Width);
                }
                fprintf(g_log, "\n");
            }
            if (td.Width * td.Height <= 4 && td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {   // 2x2 / 1x1 luminance
                fprintf(g_log, "d3d:   %s texels", tag);
                for (UINT y = 0; y < td.Height; ++y)
                    for (UINT x = 0; x < td.Width; ++x) {
                        const unsigned short* px = (const unsigned short*)((const unsigned char*)m.pData + (size_t)y * m.RowPitch) + 4 * x;
                        fprintf(g_log, " (%u,%u)=%.5g,%.5g", x, y, half_to_float(px[0]), half_to_float(px[1]));
                    }
                fprintf(g_log, "\n");
            }
            ((Unmap_t)g_orig[Unmap])(c, st, 0);
        }
        st->Release();
    }
    if (dv) dv->Release();
    tex->Release();
}
// print the first floats of a bound constant buffer (staging copy)
static void cb_dump(ID3D11DeviceContext* c, ID3D11Buffer* cb, const char* tag) {
    if (!cb) return;
    D3D11_BUFFER_DESC bd; cb->GetDesc(&bd);
    ID3D11Device* dv = nullptr; c->GetDevice(&dv);
    D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Buffer* st = nullptr;
    if (dv && SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
        c->CopyResource(st, cb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
            const float* f = (const float*)m.pData;
            UINT nf = bd.ByteWidth / 4, nzf = 0;
            for (UINT i = 0; i < nf; ++i) nzf += f[i] != 0;
            fprintf(g_log, "d3d:   %s bytes=%u nonzero floats=%u:", tag, bd.ByteWidth, nzf);
            for (UINT i = 0; i < nf && i < 256; ++i) fprintf(g_log, " %.4g", f[i]);
            fprintf(g_log, "\n");
            ((Unmap_t)g_orig[Unmap])(c, st, 0);
        }
        st->Release();
    }
    if (dv) dv->Release();
}
static void detail_big(ID3D11DeviceContext* c) {
    for (UINT slot = 0; slot < 14; ++slot) {
        ID3D11Buffer* cb = nullptr; char tag[16];
        c->VSGetConstantBuffers(slot, 1, &cb); sprintf(tag, "vs cb%u", slot); cb_dump(c, cb, tag); if (cb) cb->Release();
        cb = nullptr;
        c->PSGetConstantBuffers(slot, 1, &cb); sprintf(tag, "ps cb%u", slot); cb_dump(c, cb, tag); if (cb) cb->Release();
    }
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; c->OMGetDepthStencilState(&ds, &ref);
    ID3D11DepthStencilView* dsv = nullptr; ID3D11RenderTargetView* rtv = nullptr; c->OMGetRenderTargets(1, &rtv, &dsv);
    ID3D11RasterizerState* rs = nullptr; c->RSGetState(&rs);
    D3D11_DEPTH_STENCIL_DESC dd = {}; if (ds) ds->GetDesc(&dd);
    D3D11_RASTERIZER_DESC rd = {}; if (rs) rs->GetDesc(&rd);
    D3D11_PRIMITIVE_TOPOLOGY topo; c->IAGetPrimitiveTopology(&topo);
    fprintf(g_log, "d3d:   depth en=%d write=%d func=%d stencil=%d dsv=%p | raster fill=%d cull=%d frontCCW=%d clip=%d | topo=%d\n",
            dd.DepthEnable, dd.DepthWriteMask, dd.DepthFunc, dd.StencilEnable, (void*)dsv, rd.FillMode, rd.CullMode,
            rd.FrontCounterClockwise, rd.DepthClipEnable, topo);
    if (rs) rs->Release();
    if (ds) ds->Release();
    if (dsv) dsv->Release();
    if (rtv) rtv->Release();
}
static void detail_draw(ID3D11DeviceContext* c, const char* kind, UINT n) {
    ID3D11RenderTargetView* rtv = nullptr; c->OMGetRenderTargets(1, &rtv, nullptr);
    ID3D11Resource* rr = nullptr; D3D11_TEXTURE2D_DESC td = {};
    if (rtv) {
        rtv->GetResource(&rr);
        ID3D11Texture2D* t = nullptr;
        if (rr && SUCCEEDED(rr->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) { t->GetDesc(&td); t->Release(); }
    }
    ID3D11Resource* bb = nullptr;
    if (g_sc) g_sc->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&bb);
    ID3D11PixelShader* ps = nullptr; c->PSGetShader(&ps, nullptr, nullptr);
    ID3D11VertexShader* vs = nullptr; c->VSGetShader(&vs, nullptr, nullptr);
    D3D11_VIEWPORT vp = {}; UINT nvp = 1; c->RSGetViewports(&nvp, &vp);
    ID3D11ShaderResourceView* srv = nullptr; c->PSGetShaderResources(0, 1, &srv);
    ID3D11Resource* sr = nullptr; if (srv) srv->GetResource(&sr);
    ID3D11BlendState* bs = nullptr; FLOAT bf[4]; UINT sm; c->OMGetBlendState(&bs, bf, &sm);
    D3D11_BLEND_DESC bd = {}; if (bs) bs->GetDesc(&bd);
    fprintf(g_log, "d3d: f%ld %s n=%u rt=%p%s %ux%u fmt=%d ps=%p vs=%p vp=%.0fx%.0f srv0=%p blend=%d mask=0x%x\n", g_frame,
            kind, n, (void*)rr, rr && rr == bb ? "(BB)" : "", td.Width, td.Height, td.Format, (void*)ps, (void*)vs, vp.Width,
            vp.Height, (void*)sr, bs ? bd.RenderTarget[0].BlendEnable : -1, bs ? bd.RenderTarget[0].RenderTargetWriteMask : 0);
    print_stack_rvas("  at");
    if (n > 100 || n == 6) detail_big(c);   // n == 6: the imagespace quads (downsample, bloom, tonemap)
    // BOOT_D3DROWS=1: in lite mode still read back the textures the imagespace quads (n == 6) sample (row-seam hunt)
    static int rows = -1;
    if (rows < 0) { const char* e = getenv("BOOT_D3DROWS"); rows = e && *e == '1'; }
    if (rows && n == 6) {   // and the sampler states of slots 0..3 (filter / address modes)
        ID3D11SamplerState* ss[4] = {};
        c->PSGetSamplers(0, 4, ss);
        fprintf(g_log, "d3d:   samplers");
        for (int k = 0; k < 4; ++k) {
            D3D11_SAMPLER_DESC sd = {};
            bool ok = false;
            __try { if (ss[k]) { ss[k]->GetDesc(&sd); ok = true; } } __except (1) { ok = false; }
            fprintf(g_log, " s%d=%s filter=0x%x addr=%d,%d", k, ss[k] ? (ok ? "" : "bad") : "null", (unsigned)sd.Filter,
                    sd.AddressU, sd.AddressV);
        }
        fprintf(g_log, "\n");
    }
    for (UINT slot = 0; slot < 4 && (!g_lite || (rows && n == 6)); ++slot) {   // what this draw samples
        ID3D11ShaderResourceView* v = nullptr; c->PSGetShaderResources(slot, 1, &v);
        if (!v) continue;
        ID3D11Resource* r = nullptr; v->GetResource(&r);
        char tag[16]; sprintf(tag, "srv%u", slot);
        tex_stats(c, r, tag);
        if (r) r->Release();
        v->Release();
    }
    if (bs) bs->Release();
    if (sr) sr->Release();
    if (srv) srv->Release();
    if (vs) vs->Release();
    if (ps) ps->Release();
    if (bb) bb->Release();
    if (rr) rr->Release();
    if (rtv) rtv->Release();
}
// BOOT_D3DHACK=1 (debug only): big draws (> 100 indices) run with depth/stencil off and culling off -- splits "geometry
// rejected by depth/stencil/cull state" from "geometry transformed off-screen / shaded black"
static int g_hack = -1;
static void hack_state(ID3D11DeviceContext* c) {
    static ID3D11DepthStencilState* ds;
    static ID3D11RasterizerState* rs;
    if (!ds) {
        ID3D11Device* dv = nullptr; c->GetDevice(&dv);
        D3D11_DEPTH_STENCIL_DESC dd = {}; dd.DepthEnable = FALSE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        D3D11_RASTERIZER_DESC rd = {}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = FALSE;
        if (dv) { dv->CreateDepthStencilState(&dd, &ds); dv->CreateRasterizerState(&rd, &rs); dv->Release(); }
    }
    if (ds) c->OMSetDepthStencilState(ds, 0);
    if (rs) c->RSSetState(rs);
}
// detail frames, UI vector meshes: every vertex VB0 holds up to the highest index the draw uses
static void dump_mesh_vertices(ID3D11DeviceContext* c, UINT nverts) {
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &off);
    if (!vb || !stride) { if (vb) vb->Release(); return; }
    ID3D11Device* dv = nullptr; c->GetDevice(&dv);
    D3D11_BUFFER_DESC bd; vb->GetDesc(&bd);
    D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Buffer* st = nullptr;
    if (dv && SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
        c->CopyResource(st, vb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
            fprintf(g_log, "d3d:   meshvb stride=%u off=%u n=%u:", stride, off, nverts);
            for (UINT v = 0; v < nverts && v < 4096; ++v) {
                size_t at = off + (size_t)v * stride;
                if (at + stride > bd.ByteWidth) break;
                const unsigned char* p = (const unsigned char*)m.pData + at;
                fprintf(g_log, " ");   // raw bytes: the format (XY16i / XY32f, colour, factors) is decoded offline
                for (UINT k = 0; k < stride; ++k) fprintf(g_log, "%02x", p[k]);
            }
            fprintf(g_log, "\n");
            ((Unmap_t)g_orig[Unmap])(c, st, 0);
        }
        st->Release();
    }
    if (dv) dv->Release();
    vb->Release();
}
static void STDMETHODCALLTYPE h_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    repatch(c);
    if (g_frame == 4 && !g_dumped && InterlockedExchange(&g_dumped, 1) == 0) dump_state(c, a);
    if (g_hack < 0) { const char* h = getenv("BOOT_D3DHACK"); g_hack = h ? atoi(h) : 0; }
    if (g_hack && a > 100) hack_state(c);
    if (is_detail(g_frame) && a > 100) {   // pipeline statistics around this draw: where do the primitives get lost?
        ID3D11Device* dv = nullptr; c->GetDevice(&dv);
        D3D11_QUERY_DESC qd = {D3D11_QUERY_PIPELINE_STATISTICS, 0};
        ID3D11Query* q = nullptr;
        D3D11_VIEWPORT vp = {}; UINT nvp = 1; c->RSGetViewports(&nvp, &vp);
        if (dv && SUCCEEDED(dv->CreateQuery(&qd, &q)) && q) {
            c->Begin(q);
            ((DrawIndexed_t)g_orig[DrawIndexed])(c, a, b, d);
            c->End(q);
            D3D11_QUERY_DATA_PIPELINE_STATISTICS ps = {};
            for (int spin = 0; spin < 100000 && c->GetData(q, &ps, sizeof ps, 0) == S_FALSE; ++spin) Sleep(0);
            fprintf(g_log, "d3d:   stats IAverts=%llu IAprims=%llu VS=%llu clipIn=%llu clipOut=%llu PS=%llu | vp %.0f,%.0f "
                            "%.0fx%.0f depth %.2f..%.2f\n", ps.IAVertices, ps.IAPrimitives, ps.VSInvocations,
                    ps.CInvocations, ps.CPrimitives, ps.PSInvocations, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
                    vp.MinDepth, vp.MaxDepth);
            q->Release();
        }
        ID3D11Buffer* ib = nullptr; DXGI_FORMAT ifmt; UINT ioff = 0; c->IAGetIndexBuffer(&ib, &ifmt, &ioff);
        if (ib && dv) {   // the index data this draw reads
            D3D11_BUFFER_DESC bd; ib->GetDesc(&bd);
            D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.MiscFlags = 0;
            ID3D11Buffer* st = nullptr;
            if (SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
                c->CopyResource(st, ib);
                D3D11_MAPPED_SUBRESOURCE m;
                if (ioff + 2ull * (b + (a < 18 ? 18 : a)) > bd.ByteWidth) {   // an offset/range past the buffer: say so, read nothing
                    fprintf(g_log, "d3d:   ib BAD RANGE bytes=%u fmt=%d off=%u start=%u n=%u (from %p)\n", bd.ByteWidth, ifmt, ioff, b, a,
                            _ReturnAddress());
                } else if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
                    const unsigned short* ix = (const unsigned short*)((const char*)m.pData + ioff) + b;
                    UINT nz = 0, mx = 0;
                    for (UINT i = 0; i < a && (ioff + 2 * (b + i)) < bd.ByteWidth; ++i) { nz += ix[i] != 0; if (ix[i] > mx) mx = ix[i]; }
                    fprintf(g_log, "d3d:   ib bytes=%u usage=%d fmt=%d off=%u start=%u: %u non-zero of %u, max %u:", bd.ByteWidth,
                            bd.Usage, ifmt, ioff, b, nz, a, mx);
                    for (UINT i = 0; i < 18; ++i) fprintf(g_log, " %u", ix[i]);
                    fprintf(g_log, "\n");
                    if (a >= 4000 && a <= 6000) {   // UI vector meshes (Bethesda logo): the whole index list
                        fprintf(g_log, "d3d:   meshib base=%d n=%u:", d, a);
                        for (UINT i = 0; i < a && (ioff + 2 * (b + i)) < bd.ByteWidth; ++i) fprintf(g_log, " %u", ix[i]);
                        fprintf(g_log, "\n");
                        dump_mesh_vertices(c, (UINT)((INT)mx + d + 1));
                    }
                    ((Unmap_t)g_orig[Unmap])(c, st, 0);
                }
                st->Release();
            }
        }
        if (ib) ib->Release();
        if (dv) dv->Release();
    }
    if (is_detail(g_frame)) detail_draw(c, "DrawIndexed", a);
    count_draw();
    ((DrawIndexed_t)g_orig[DrawIndexed])(c, a, b, d);
}
typedef void (STDMETHODCALLTYPE* Draw_t)(ID3D11DeviceContext*, UINT, UINT);
// detail frames: the first vertices of a non-indexed draw (Scaleform glyph / UI quads) as floats, read back from VB0
static void dump_draw_vertices(ID3D11DeviceContext* c, UINT count, UINT first) {
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &off);
    if (!vb || !stride) { if (vb) vb->Release(); return; }
    ID3D11Device* dv = nullptr; c->GetDevice(&dv);
    D3D11_BUFFER_DESC bd; vb->GetDesc(&bd);
    D3D11_BUFFER_DESC sd = bd; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Buffer* st = nullptr;
    if (dv && SUCCEEDED(dv->CreateBuffer(&sd, nullptr, &st)) && st) {
        c->CopyResource(st, vb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(((Map_t)g_orig[Map])(c, st, 0, D3D11_MAP_READ, 0, &m))) {
            UINT n = count < 18 ? count : 18;
            fprintf(g_log, "d3d:   verts stride=%u first=%u:", stride, first);
            for (UINT v = 0; v < n; ++v) {
                size_t at = off + (size_t)(first + v) * stride;
                if (at + stride > bd.ByteWidth) break;
                const float* f = (const float*)((const char*)m.pData + at);
                fprintf(g_log, " [");
                for (UINT k = 0; k < stride / 4 && k < 6; ++k) fprintf(g_log, "%s%.4g", k ? " " : "", f[k]);
                fprintf(g_log, "]");
            }
            fprintf(g_log, "\n");
            ((Unmap_t)g_orig[Unmap])(c, st, 0);
        }
        st->Release();
    }
    if (dv) dv->Release();
    vb->Release();
}
static void STDMETHODCALLTYPE h_Draw(ID3D11DeviceContext* c, UINT a, UINT b) {
    repatch(c);
    if (is_detail(g_frame)) { detail_draw(c, "Draw", a); dump_draw_vertices(c, a, b); }
    count_draw();
    ((Draw_t)g_orig[Draw])(c, a, b);
}
typedef void (STDMETHODCALLTYPE* DrawIndexedInstanced_t)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
static void STDMETHODCALLTYPE h_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    repatch(c);
    if (is_detail(g_frame)) detail_draw(c, "DrawIndexedInstanced", a);
    count_draw();
    ((DrawIndexedInstanced_t)g_orig[DrawIndexedInstanced])(c, a, b, d, e, f);
}
typedef void (STDMETHODCALLTYPE* DrawInstanced_t)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
static void STDMETHODCALLTYPE h_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    repatch(c);
    if (is_detail(g_frame)) detail_draw(c, "DrawInstanced", a);
    count_draw();
    ((DrawInstanced_t)g_orig[DrawInstanced])(c, a, b, d, e);
}
typedef void (STDMETHODCALLTYPE* OMSetRenderTargets_t)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
static void STDMETHODCALLTYPE h_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    repatch(c);
    InterlockedIncrement(&g_s.rtBinds);
    g_s.rtv = (n && r) ? (void*)r[0] : nullptr;
    g_s.dsv = d;
    if (!g_s.rtv) InterlockedIncrement(&g_s.rtNull);
    ((OMSetRenderTargets_t)g_orig[OMSetRenderTargets])(c, n, r, d);
}
typedef void (STDMETHODCALLTYPE* RSSetViewports_t)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
static void STDMETHODCALLTYPE h_RSSetViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) {
    repatch(c);
    if (n && v) { g_s.vw = v[0].Width; g_s.vh = v[0].Height; }
    ((RSSetViewports_t)g_orig[RSSetViewports])(c, n, v);
}
typedef void (STDMETHODCALLTYPE* ClearDSV_t)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
static void STDMETHODCALLTYPE h_ClearDSV(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT flags, FLOAT d, UINT8 st) {
    repatch(c);
    if (is_detail(g_frame))
        fprintf(g_log, "d3d: f%ld clearDSV dsv=%p flags=%u depth=%.3f stencil=%u after %ld draws this frame\n", g_frame,
                (void*)v, flags, d, st, g_s.draws);
    ((ClearDSV_t)g_orig[ClearDepthStencilView])(c, v, flags, d, st);
}
typedef void (STDMETHODCALLTYPE* ClearRTV_t)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
static void STDMETHODCALLTYPE h_ClearRTV(ID3D11DeviceContext* c, ID3D11RenderTargetView* r, const FLOAT col[4]) {
    repatch(c);
    InterlockedIncrement(&g_s.clears);
    if ((g_frame >= 4 && g_frame < 6) || is_detail(g_frame))
        fprintf(g_log, "d3d: f%ld clear rtv=%p (%.2f,%.2f,%.2f,%.2f) after %ld draws this frame\n", g_frame, (void*)r,
                col[0], col[1], col[2], col[3], g_s.draws);
    for (int i = 0; i < 4; ++i) g_s.clr[i] = col[i];
    ((ClearRTV_t)g_orig[ClearRenderTargetView])(c, r, col);
}
// the D3D11 runtime rewrites the immediate context's method table (stored inside the object) -- after Present in the
// boot host, more often in retail -- and may write a different implementation variant back. Re-apply the hooks from
// Present AND from every hooked call, taking the slot's current value as the new original when it is not our hook.
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain* sc, UINT sync, UINT flags);
// thread-safe re-hook: read the slot once, never take our own hook as the "original" (two threads racing through
// patch() did exactly that -> the hook called itself until the stack overflowed: retail went silent at ~frame 200,
// when the menu thread starts drawing next to the movie thread), and swap with a compare-exchange
static void rehook(void** vt, int slot, void* hook, void** orig) {
    void* cur = vt[slot];
    if (cur == hook) return;
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *orig = cur;
    InterlockedCompareExchangePointer(&vt[slot], hook, cur);
    // the protection is not restored: another thread may be writing the same page right now (debug tool)
}
static void repatch(ID3D11DeviceContext* c) {
    InterlockedIncrement(&g_totalCalls);
    if (!c || c != g_ctx) return;
    // the swap chain's Present slot too: an overlay (Steam's GameOverlayRenderer64 in retail) may install its own
    // Present hook a few seconds in and drop ours -- the trace then went silent at frame ~120-240. Chain to it.
    if (g_sc) {
        void** svt = *(void***)g_sc;
        if (svt[Present] != (void*)h_Present) {
            HMODULE mod = nullptr;
            char mname[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)svt[Present], &mod))
                GetModuleFileNameA(mod, mname, MAX_PATH);
            fprintf(g_log, "d3d: Present slot taken over at frame %ld by %s -- re-hooked, chaining to it\n", g_frame, mname);
            rehook(svt, Present, (void*)h_Present, &g_origPresent);
        }
    }
    void** vt = *(void***)c;
    static const int slots[] = {PSSetShader, VSSetShader, DrawIndexed, Draw, DrawIndexedInstanced, DrawInstanced,
                                OMSetRenderTargets, RSSetViewports, ClearRenderTargetView, PSSetShaderResources, Map, Unmap,
                                ClearDepthStencilView};
    static void* const hooks[] = {(void*)h_PSSetShader, (void*)h_VSSetShader, (void*)h_DrawIndexed, (void*)h_Draw,
                                  (void*)h_DrawIndexedInstanced, (void*)h_DrawInstanced, (void*)h_OMSetRenderTargets,
                                  (void*)h_RSSetViewports, (void*)h_ClearRTV, (void*)h_PSSetSRV, (void*)h_Map, (void*)h_Unmap,
                                  (void*)h_ClearDSV};
    for (int i = 0; i < 13; ++i)
        rehook(vt, slots[i], hooks[i], &g_orig[slots[i]]);
}
typedef HRESULT (STDMETHODCALLTYPE* Present_t)(IDXGISwapChain*, UINT, UINT);
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    LONG f = InterlockedIncrement(&g_frame);
    g_sc = sc;
    d3dshot::on_present(sc);   // BOOT_SHOT / proxy `shot`: the finished frame, before the trace's own readbacks
    if (InterlockedExchange(&d3dshot::g_detail_req, 0)) {
        g_dyn_detail = f;
        fprintf(g_log, "d3d: frame %ld is a detail frame (shot d3d_*)\n", f);
    }
    if (f <= 3) print_stack_rvas("present");
    if ((f == 5 || f % 200 == 0 || is_detail(f - 1)) && g_ctx) {   // read the back buffer back just before Present: did the frame draw anything?
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
            D3D11_TEXTURE2D_DESC td; bb->GetDesc(&td);
            ID3D11Device* dv = nullptr; bb->GetDevice(&dv);
            D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
            ID3D11Texture2D* st = nullptr;
            if (td.SampleDesc.Count == 1 && dv && SUCCEEDED(dv->CreateTexture2D(&sd, nullptr, &st)) && st) {
                g_ctx->CopyResource(st, bb);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(((Map_t)g_orig[Map])(g_ctx, st, 0, D3D11_MAP_READ, 0, &m))) {
                    long nz = 0;
                    for (UINT y = 0; y < td.Height; ++y) {
                        const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                        for (UINT x = 0; x < td.Width; ++x) nz += (row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) != 0;
                    }
                    fprintf(g_log, "d3d: backbuffer %ux%u fmt=%d before present %ld: %ld non-black px\n", td.Width,
                            td.Height, td.Format, f, nz);
                    char name[300];   // save it (RGBA8 -> 32-bit BGRA bottom-up BMP); GDI captures of a DXGI window are black
                    sprintf_s(name, "%sframe%ld.bmp", g_prefix, f);
                    if (FILE* fp = fopen(name, "wb")) {
                        BITMAPFILEHEADER fh = {}; BITMAPINFOHEADER ih = {};
                        ih.biSize = sizeof ih; ih.biWidth = (LONG)td.Width; ih.biHeight = (LONG)td.Height;
                        ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
                        fh.bfType = 0x4d42; fh.bfOffBits = sizeof fh + sizeof ih;
                        fh.bfSize = fh.bfOffBits + td.Width * td.Height * 4;
                        fwrite(&fh, sizeof fh, 1, fp); fwrite(&ih, sizeof ih, 1, fp);
                        unsigned char* line = (unsigned char*)malloc(td.Width * 4);
                        for (UINT y = td.Height; y-- > 0;) {
                            const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                            for (UINT x = 0; x < td.Width; ++x) {
                                line[4 * x] = row[4 * x + 2]; line[4 * x + 1] = row[4 * x + 1];
                                line[4 * x + 2] = row[4 * x]; line[4 * x + 3] = 255;
                            }
                            fwrite(line, td.Width * 4, 1, fp);
                        }
                        free(line);
                        fclose(fp);
                    }
                    ((Unmap_t)g_orig[Unmap])(g_ctx, st, 0);
                }
                st->Release();
            } else fprintf(g_log, "d3d: backbuffer readback skipped (samples=%u)\n", td.SampleDesc.Count);
            if (dv) dv->Release();
            bb->Release();
        }
    }
    HRESULT hr = ((Present_t)g_origPresent)(sc, sync, flags);
    if (f <= g_limit || f % 60 == 0) {
        fprintf(g_log, "d3d: frame %ld present=0x%08lx draws=%ld nullPS=%ld nullVS=%ld rtBinds=%ld (null %ld) rtv=%p dsv=%p "
                        "viewport=%.0fx%.0f clears=%ld clr=(%.2f,%.2f,%.2f,%.2f) srvSets=%ld (null %ld) maps=%ld (fail %ld) nonzero=%ld\n",
                f, (unsigned long)hr, g_s.draws, g_s.nullPs, g_s.nullVs, g_s.rtBinds, g_s.rtNull, g_s.rtv, g_s.dsv,
                g_s.vw, g_s.vh, g_s.clears, g_s.clr[0], g_s.clr[1], g_s.clr[2], g_s.clr[3], g_s.srvSets, g_s.srvNull, g_s.maps, g_s.mapFail, g_s.nzBytes);
        fflush(g_log);
    }

    // the D3D11 runtime rewrites the immediate context's method table (stored inside the object) after Present:
    // re-apply the hooks every frame, or every count after frame 1 reads 0 (2026-10-27: that looked like "no draws")
    if (g_ctx) repatch(g_ctx);
    float vw = g_s.vw, vh = g_s.vh;
    g_s = Stats{};
    g_s.vw = vw; g_s.vh = vh;
    return hr;
}
static void patch(void** vt, int slot, void* to, void** orig) {
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *orig = vt[slot];
    vt[slot] = to;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
}
typedef HRESULT (WINAPI* Create_t)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                   const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
                                   ID3D11DeviceContext**);
static Create_t g_create;
static HRESULT WINAPI h_Create(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE m, UINT fl, const D3D_FEATURE_LEVEL* lv, UINT nlv,
                               UINT sdk, const DXGI_SWAP_CHAIN_DESC* scd, IDXGISwapChain** sc, ID3D11Device** dev,
                               D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx) {
    HRESULT hr = g_create(a, t, m, fl, lv, nlv, sdk, scd, sc, dev, got, ctx);
    fprintf(g_log, "d3d: D3D11CreateDeviceAndSwapChain hr=0x%08lx driver=%d flags=0x%x swapchain=%p ctx=%p buf=%ux%u fmt=%d\n",
            (unsigned long)hr, (int)t, fl, sc ? (void*)*sc : nullptr, ctx ? (void*)*ctx : nullptr,
            scd ? scd->BufferDesc.Width : 0, scd ? scd->BufferDesc.Height : 0, scd ? (int)scd->BufferDesc.Format : -1);
    fflush(g_log);
    if (SUCCEEDED(hr) && ctx && *ctx && sc && *sc) {
        g_ctx = *ctx;
        void** vt = *(void***)*ctx;
        patch(vt, PSSetShader, (void*)h_PSSetShader, &g_orig[PSSetShader]);
        patch(vt, VSSetShader, (void*)h_VSSetShader, &g_orig[VSSetShader]);
        patch(vt, DrawIndexed, (void*)h_DrawIndexed, &g_orig[DrawIndexed]);
        patch(vt, Draw, (void*)h_Draw, &g_orig[Draw]);
        patch(vt, DrawIndexedInstanced, (void*)h_DrawIndexedInstanced, &g_orig[DrawIndexedInstanced]);
        patch(vt, DrawInstanced, (void*)h_DrawInstanced, &g_orig[DrawInstanced]);
        patch(vt, OMSetRenderTargets, (void*)h_OMSetRenderTargets, &g_orig[OMSetRenderTargets]);
        patch(vt, RSSetViewports, (void*)h_RSSetViewports, &g_orig[RSSetViewports]);
        patch(vt, ClearRenderTargetView, (void*)h_ClearRTV, &g_orig[ClearRenderTargetView]);
        patch(vt, ClearDepthStencilView, (void*)h_ClearDSV, &g_orig[ClearDepthStencilView]);
        patch(vt, PSSetShaderResources, (void*)h_PSSetSRV, &g_orig[PSSetShaderResources]);
        patch(vt, Map, (void*)h_Map, &g_orig[Map]);
        if (dev && *dev) patch(*(void***)*dev, 22, (void*)h_CreateRS, (void**)&g_origCreateRS);
        if (dev && *dev) patch(*(void***)*dev, 11, (void*)h_CreateIL, (void**)&g_origCreateIL);
        if (dev && *dev) patch(*(void***)*dev, 3, (void*)h_CreateBuf, (void**)&g_origCreateBuf);
        if (dev && *dev) install_create_fail_hooks(*(void***)*dev);
        patch(vt, Unmap, (void*)h_Unmap, &g_orig[Unmap]);
        patch(*(void***)*sc, Present, (void*)h_Present, &g_origPresent);
    }
    return hr;
}
// spec: the per-Present summary limit (frames 1..spec, then every 60th); frames: detail spec (see parse_frames);
// log: output stream (default stderr); prefix: BMP path prefix. The redirect patches the MAIN module's IAT, so
// the same code traces our boot.exe or, loaded by the capture proxy, retail SkyrimSE.exe.
static void install(const char* spec, const char* frames = nullptr, FILE* log = nullptr, const char* prefix = nullptr) {
    g_limit = atoi(spec);
    g_lite = strchr(spec, 'L') || strchr(spec, 'l');
    d3dshot::g_trace_owns = true;   // d3dshot::hook_present() then installs nothing of its own
    if (frames) parse_frames(frames);
    if (log) g_log = log;
    if (prefix) strncpy_s(g_prefix, prefix, _TRUNCATE);
    // heartbeat: every 5 s the Present count, total draws and total hooked context calls. Frames frozen while
    // calls grow = Present hook lost; everything frozen = the game stopped calling D3D (hang / stall).
    CreateThread(nullptr, 0, [](void*) -> DWORD {
        for (int t = 5;; t += 5) {
            Sleep(5000);
            fprintf(g_log, "d3d: tick %ds frame=%ld draws=%ld calls=%ld\n", t, g_frame, g_totalDraws, g_totalCalls);
            fflush(g_log);
        }
    }, nullptr, 0, nullptr);
    if (g_limit <= 0) g_limit = 30;
    g_create = (Create_t)GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDeviceAndSwapChain");
    if (!scaffold::redirect("d3d11.dll", "D3D11CreateDeviceAndSwapChain", (void*)h_Create))
        fprintf(g_log, "d3d: no IAT slot for D3D11CreateDeviceAndSwapChain\n");
    else
        fprintf(g_log, "d3d: tracing the first %d frames, then every 60th\n", g_limit);
}
}  // namespace d3dtrace
