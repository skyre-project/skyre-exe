// scaffold/nifenv.h -- what a headless host needs before the engine's NiStream/BSStream can load a mesh.
// Scaffolding, NOT game code (project-internal tooling sections 4-5):
//   * G1 d3d11 fake: the renderer data's device pointer (DAT_143331f40 + 0x48, RendererData::device) -> a host object
//     whose vtable answers [2] Release (no-op) and [3] CreateBuffer (S_OK, *out = a dummy buffer whose [2] Release is
//     a no-op). The engine keeps its CPU copies of vertex/index data in the geometry record, which the dump reads.
//     Stands in for the D3D11 device that BSGraphics::Renderer::Init (sub_141007b70 -> sub_141012060) creates.
//   * G2 resource manager: DAT_14331d7c0 = &DAT_1420d9530 (the static BSShaderResourceManager object, vtable already in
//     its first qword), as the renderer/shader static init sub_1414ea2d0 assigns it (that whole function is not run).
//   * BSTextureDB (sub_140fd5e10, Main::Init): BSLightingShaderProperty::LinkObject requests the texture set's
//     textures through it (sub_14153b3d0 -> sub_1414ec0a0 -> sub_140fd39a0);
//   * G3 statics: material manager + default materials (sub_141562320, sub_141575830, sub_141524950, sub_1414e6c10), as
//     Main::Init / the shader library init build them.
//   * class registration as NiInit's library inits do: NiMain sub_140f06330, BS shader classes sub_1414eb200, BS
//     extra classes sub_140fd1d50, NiCollision sub_140f25680, animation sub_140f67230, particles sub_140f9ebc0, and the
//     Havok/bhk library sub_1410952f0 (which also brings up the Havok memory system: the router TLS slot the bhk loaders
//     allocate through). Called directly; NiInit sub_140eaea80 would run every queued library.
//   * G7: every registered class not in the host's supported set is re-registered (sub_140ee5570) with a create
//     function that returns NULL -- Load1 then skips the block with the header's size table (engine-native path).
#pragma once
#include <windows.h>
#include <string.h>
#include <set>
#include <string>
#include <vector>

extern "C" {
extern char DAT_143331f40[];          // renderer data (RendererData); +0x48 = ID3D11Device*
extern void* DAT_14331d7c0;           // BSShaderResourceManager*
extern char DAT_1420d9530[];          // the static BSShaderResourceManager instance
extern char* DAT_14331c500;           // NiStream loader registry (NiTStringPointerMap)
void sub_141562320(); void sub_141575830(); void sub_141524950(); void sub_1414e6c10();
void sub_140f06330(void* unused); void sub_1414eb200(); void sub_140fd1d50();
void sub_140f25680(); void sub_140f67230(); void sub_140f9ebc0();   // NiCollision, animation, particle library inits
void sub_1410952f0();
void* sub_140fd5e10();                // BSTextureDB set-up (Main::Init, right after BSResource)                 // Havok/bhk library init (Havok base system + memory router TLS slot, 55 bhk classes)
int sub_140ee5570(const char* name, void* createFn);   // NiStream::RegisterLoader
}

namespace scaffold {
// ---- G1: fake ID3D11Device (only Release / CreateBuffer are reached on the load path) ----
static long __stdcall d3d_noop_release(void*) { return 0; }
static long __stdcall d3d_qi(void*, const void*, void** o) { if (o) *o = 0; return 0x80004002; }
static long __stdcall d3d_addref(void*) { return 1; }
static void* g_d3d_buffer_vt[3] = {(void*)d3d_qi, (void*)d3d_addref, (void*)d3d_noop_release};
struct FakeBuffer { void** vt; };
static FakeBuffer g_d3d_buffer = {g_d3d_buffer_vt};
static unsigned g_d3d_create_calls;
static long __stdcall d3d_create_buffer(void*, const void* desc, const void* init, void** out) {
    ++g_d3d_create_calls;
    if (out) *out = &g_d3d_buffer;
    return 0;
}
static long __stdcall d3d_unexpected(void*) {
    fprintf(stderr, "nifenv: unexpected ID3D11Device call\n");
    fflush(stderr);
    _exit(5);
}
static void* g_d3d_device_vt[64];
struct FakeDevice { void** vt; };
static FakeDevice g_d3d_device = {g_d3d_device_vt};

static void install_fake_device() {
    for (int i = 0; i < 64; ++i) g_d3d_device_vt[i] = (void*)d3d_unexpected;
    g_d3d_device_vt[0] = (void*)d3d_qi;
    g_d3d_device_vt[1] = (void*)d3d_addref;
    g_d3d_device_vt[2] = (void*)d3d_noop_release;
    g_d3d_device_vt[3] = (void*)d3d_create_buffer;
    *(void**)(DAT_143331f40 + 0x48) = &g_d3d_device;      // G1
    DAT_14331d7c0 = DAT_1420d9530;                         // G2
}

// ---- G7: NULL-creating loader for every class outside `keep` ----
static void* skip_create() { return 0; }
// registry: {vtbl, u32 buckets +8, node** +0x10, u32 count +0x18}; node {next, const char* name, create fn}
static std::vector<std::string> registered_names() {
    std::vector<std::string> v;
    char* map = DAT_14331c500;
    if (!map) return v;
    unsigned nb = *(unsigned*)(map + 8);
    void*** buckets = *(void****)(map + 0x10);
    for (unsigned i = 0; i < nb && buckets; ++i)
        for (void** n = buckets[i]; n; n = (void**)n[0])
            if (n[1]) v.push_back((const char*)n[1]);
    return v;
}
static size_t skip_unsupported(const std::set<std::string>& keep) {
    static std::vector<std::string> names;                 // the registry keeps the key pointer
    names = registered_names();
    size_t n = 0;
    for (auto& s : names)
        if (!keep.count(s)) { sub_140ee5570(s.c_str(), (void*)skip_create); ++n; }
    return n;
}

// the whole set-up, in the order the engine's start-up does it
static void init_nif_env(const std::set<std::string>& keep) {
    sub_140fd5e10();
    sub_141562320();
    sub_141575830();
    sub_141524950();
    sub_1414e6c10();
    sub_140f06330(0);
    sub_1414eb200();
    sub_140fd1d50();
    sub_140f25680();
    sub_140f67230();
    sub_140f9ebc0();
    sub_1410952f0();
    install_fake_device();
    size_t n = skip_unsupported(keep);
    fprintf(stderr, "nifenv: %zu classes registered, %zu outside the supported set load as NULL (G7)\n",
            registered_names().size(), n);
}
}  // namespace scaffold
