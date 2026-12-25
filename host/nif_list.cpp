// nif_list.cpp -- runnable host #10: load meshes with the engine's own NiStream/BSStream and dump the live scene
// graph in exactly project-internal tooling's format (its docstring is the spec).
//
// Thin scaffolding, NOT Bethesda code. It mirrors what engine code does:
//   * retail's static initialisers (scaffold/staticinit.h: NiRTTI objects, critical sections, BSFixedString statics,
//     the NiMain library queueing), BSResource with the mesh archives registered (scaffold/resource.h);
//   * scaffold/nifenv.h: material manager + defaults, class registration (NiMain, BS shader, BS extra), the d3d11 fake
//     device + BSShaderResourceManager pointer (G1/G2), and the engine-native "create returns NULL" loader for every
//     class outside the supported (oracle starter) set (G7);
//   * per mesh, what BSModelDB does: a BSStream (NiStream ctor sub_140ee3980 + BSStream vptr), a
//     BSResourceNiBinaryStream on the path (ctor sub_140f011e0), BSStream::Load(name, stream) (sub_140fd1530).
// Host instrumentation (measurement only, no behaviour change):
//   * a NiStream post-process function (registered with the engine's sub_140ee5770, as the animation library registers
//     its own) runs after LinkObject/PostLinkObject, while the object table +0x218 still holds every block in file
//     order: the host takes a reference to each object (refcount +8) so the dump can address blocks by index;
//   * the binary stream's read function pointer (+0x10) is wrapped to count the bytes each block's LoadBinary consumes
//     (attributed to the block index Load1 is at, NiStream +0x2e0) -> "bytes=<parsed>/<size>".
// Usage (from the game folder): nif_list <out.txt> <mesh path | @list file> ...
//   output: per mesh "file <path>" then the oracle's lines; a mesh that fails prints "file <path> LOAD FAILED <err> <msg>".
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "coverage.h"   // HOST_COVERAGE=out.txt HOST_COVERAGE_MAP=<this exe's map>: functions entered
#include "scaffold/common.h"
#include "scaffold/staticinit.h"
#include "scaffold/resource.h"
#include "scaffold/nifenv.h"
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

extern "C" {
extern char vtbl_1417eedc8[];                                  // BSStream vftable
void** sub_140ee3980(void** self);                             // NiStream ctor
void* sub_140f011e0(void* self, const char* path, bool a3, void* a4);   // BSResourceNiBinaryStream(path)
void sub_140f014c0(void* self);                                // BSResourceNiBinaryStream dtor
char sub_140fd1530(char* self, const char* path, void** stream, void* unused);   // BSStream::Load(name, stream)
void sub_14019b3a0(void* self);                                // BSStream dtor
void sub_140ee5770(void (*fn)(void* stream, void* root));      // NiStream::RegisterPostProcessFunction
}

using scaffold::F;

static const char* const STARTER[] = {
    "NiNode", "BSFadeNode", "BSTriShape", "BSSubIndexTriShape", "BSDynamicTriShape", "BSLightingShaderProperty",
    "BSShaderTextureSet", "NiAlphaProperty", "BSXFlags", "NiStringExtraData", "NiIntegerExtraData", "NiFloatExtraData",
    "NiBooleanExtraData", "NiStringsExtraData", "BSBehaviorGraphExtraData", "BSInvMarker", "BSBound", "NiSkinInstance",
    "BSDismemberSkinInstance", "NiSkinData", "NiSkinPartition", "BSMultiBound", "BSMultiBoundOBB", "BSMultiBoundAABB",
    "BSMultiBoundNode", "BSOrderedNode", "BSValueNode", "BSFurnitureMarkerNode", "BSTreeNode", "BSLeafAnimNode",
    "NiBillboardNode", "NiSwitchNode"};

// ---------------------------------------------------------------------------------------------- instrumentation
struct Capture {
    char* stream = 0;                  // NiStream being loaded
    std::vector<char*> objs;           // object table at post-process time (file order, NULL = skipped block)
    std::vector<unsigned> sizes;       // block sizes
    struct Rd { unsigned idx, pos, got; };
    std::vector<Rd> reads;             // every read: (block index Load1 is at, stream position, bytes)
    std::map<unsigned, unsigned> parsed;   // block index -> bytes read by its LoadBinary
    bool taken = false;
};
static Capture g_cap;
typedef unsigned (*IOFn)(void* s, void* buf, unsigned n, unsigned* comp, unsigned count);
static IOFn g_real_read;
static unsigned g_skipped;   // bytes skipped through slot 2 (the stream's +8 position does not count them)
static unsigned counting_read(void* s, void* buf, unsigned n, unsigned* comp, unsigned count) {
    unsigned pos = F<unsigned>(s, 8) + g_skipped;
    unsigned got = g_real_read(s, buf, n, comp, count);
    if (g_cap.stream) g_cap.reads.push_back(Capture::Rd{F<unsigned>(g_cap.stream, 0x2e0), pos, got});
    static bool trace = getenv("NIF_TRACE") != NULL;
    if (trace) fprintf(stderr, "  read blk %u pos %u n %u -> %u (ret %p)\n", g_cap.stream ? F<unsigned>(g_cap.stream, 0x2e0) : 0,
                       pos, n, got, _ReturnAddress());
    return got;
}
// slot 5 of NiBinaryStream (SetEndianSwap, sub_140f016e0 for BSResourceNiBinaryStream) re-installs the read function
// pointer: the host's copy of the stream vtable wraps it so the counting read stays in place
static void* g_bin_vt[8];
typedef void (*SwapFn)(void* self, bool swap);
static SwapFn g_real_swap;
typedef void (*SkipFn)(void* self, unsigned n);
static SkipFn g_real_skip;
static void wrapped_skip(void* self, unsigned n) {   // slot 2: Load1 skips a NULL block's bytes with it
    g_real_skip(self, n);
    g_skipped += n;
}
static void wrapped_swap(void* self, bool swap) {
    g_real_swap(self, swap);
    IOFn r = F<IOFn>(self, 0x10);
    if (r != counting_read) { g_real_read = r; *(IOFn*)((char*)self + 0x10) = counting_read; }
}
static void post_process(void* stream, void*) {
    if (g_cap.taken) return;
    g_cap.taken = true;
    char* s = (char*)stream;
    unsigned cap = F<unsigned>(s, 0x218 + 0x10);
    char** data = F<char**>(s, 0x218 + 8);
    for (unsigned i = 0; i < cap; ++i) {
        char* o = data ? data[i] : 0;
        if (o) _InterlockedIncrement((volatile long*)(o + 8));
        g_cap.objs.push_back(o);
    }
}

// ---------------------------------------------------------------------------------------------- dump helpers
static const char* class_of(const char* o) {
    typedef const char** (*RttiFn)(const void*);
    const char** rtti = ((RttiFn)(*(void***)o)[2])(o);
    return rtti && rtti[0] ? rtti[0] : "?";
}
static std::string fx(const void* p, int n) {             // n floats as raw bits
    std::string s;
    char b[16];
    for (int i = 0; i < n; ++i) { snprintf(b, sizeof b, "%s%08x", i ? "," : "", F<unsigned>(p, 4 * i)); s += b; }
    return s;
}
static std::string qs(const char* p) {                    // oracle string encoding
    if (!p) return "-";
    std::string s = "\"";
    char b[8];
    for (const unsigned char* q = (const unsigned char*)p; *q; ++q) {
        if (*q >= 0x20 && *q < 0x7f && *q != '"') s += (char)*q;
        else { snprintf(b, sizeof b, "\\x%02x", *q); s += b; }
    }
    return s + "\"";
}
static std::string hx(unsigned long long v, int w) { char b[24]; snprintf(b, sizeof b, "%0*llx", w, v); return b; }
static std::string hashb(const void* p, size_t n) {
    if (!p || !n) return "-";
    return hx(scaffold::fnv64(p, n, 0xcbf29ce484222325ull), 16);   // nif_oracle: standard FNV-1a 64 basis
}

struct Dumper {
    std::map<const char*, int> index;                    // live object -> block index
    std::string ref(const void* o) const {
        auto it = index.find((const char*)o);
        return it == index.end() ? "-1" : std::to_string(it->second);
    }
    std::string refs(char* const* data, unsigned n) const {
        std::string s = "[";
        for (unsigned i = 0; i < n; ++i) { if (i) s += ","; s += data ? ref(data[i]) : "-1"; }
        return s + "]";
    }
    // NiObjectNET: name +0x10, controller +0x18, extra data array +0x20 / u16 count +0x28
    std::string objnet(const char* o) const {
        std::vector<int> ex;
        char** e = F<char**>(o, 0x20);
        for (unsigned i = 0; i < F<unsigned short>(o, 0x28); ++i)
            if (e && e[i]) { auto it = index.find(e[i]); if (it != index.end()) ex.push_back(it->second); }
        std::sort(ex.begin(), ex.end());
        std::string s = "extra=[";
        for (size_t i = 0; i < ex.size(); ++i) s += (i ? "," : "") + std::to_string(ex[i]);
        return s + "] ctrl=" + ref(F<char*>(o, 0x18));
    }
    // NiAVObject: flags +0xF4, rotate +0x48 (9f), translate +0x6c, scale +0x78, collision +0x40
    std::string av(const char* o) const {
        return objnet(o) + " flags=" + hx(F<unsigned>(o, 0xf4), 8) + " t=" + fx(o + 0x6c, 3) + " r=" + fx(o + 0x48, 9) +
               " s=" + fx(o + 0x78, 1) + " coll=" + ref(F<char*>(o, 0x40));
    }
    // NiNode children NiTObjectArray: data +0x118, used bound u16 +0x122
    std::string node(const char* o) const {
        return av(o) + " children=" + refs(F<char**>(o, 0x118), F<unsigned short>(o, 0x122));
    }
    std::string trishape(const char* o) const;
    std::string block(const char* o, const std::string& cls) const;
};

std::string Dumper::trishape(const char* o) const {
    unsigned long long desc = F<unsigned long long>(o, 0x148);
    unsigned nt = F<unsigned short>(o, 0x158), nv = F<unsigned short>(o, 0x15a);
    const char* rec = F<const char*>(o, 0x138);
    bool dyn = F<unsigned char>(o, 0x150) == 4;
    std::string vh = "-", ih = "-";
    if (rec && getenv("NIF_DEBUG")) {
        fprintf(stderr, "rec %p:", (void*)rec);
        for (int i = 0; i < 7; ++i) fprintf(stderr, " %016llx", F<unsigned long long>(rec, 8 * i));
        fprintf(stderr, "\n");
        for (int k = 4; k < 7; ++k) {
            const unsigned char* b = F<const unsigned char*>(rec, 8 * k);
            if ((unsigned long long)b > 0x10000) {
                fprintf(stderr, "  +%x:", 8 * k);
                for (int i = 0; i < 24; ++i) fprintf(stderr, " %02x", b[i]);
                fprintf(stderr, "\n");
            }
        }
    }
    if (rec) {
        const void* vb = F<const void*>(rec, dyn ? 0x28 : 0x20);
        const void* ib = F<const void*>(rec, dyn ? 0x30 : 0x28);
        vh = hashb(vb, (size_t)nv * ((desc & 0xf) * 4));
        if (const char* dbg = getenv("NIF_DUMPV")) {
            if (FILE* df = fopen(dbg, "ab")) { fwrite(vb, 1, (size_t)nv * ((desc & 0xf) * 4), df); fclose(df); }
        }
        ih = hashb(ib, (size_t)nt * 6);
    }
    std::string s = av(o) + " bound=" + fx(o + 0x110, 4) + " skin=" + ref(F<char*>(o, 0x130)) + " shader=" +
                    ref(F<char*>(o, 0x128)) + " alpha=" + ref(F<char*>(o, 0x120)) + " desc=" + hx(desc, 16) +
                    " ntri=" + std::to_string(nt) + " nvert=" + std::to_string(nv) + " vhash=" + vh + " ihash=" + ih +
                    (F<const void*>(o, 0x140) ? " pdata=* phash=*" : " pdata=0 phash=-");   // count not kept (only the array)
    return s;
}

// Field placement in the live objects: analysis of each class's LoadBinary/LinkObject (hosts2 log). A field the
// engine does not retain prints "*" (regress.py masks the same field of the oracle line).
static void put(std::vector<unsigned char>& v, const void* p, size_t n) {
    if (p) v.insert(v.end(), (const unsigned char*)p, (const unsigned char*)p + n);
    else v.insert(v.end(), n, 0);
}
std::string Dumper::block(const char* o, const std::string& c) const {
    static const char* const NAMELESS[] = {"BSShaderTextureSet", "NiSkinInstance", "BSDismemberSkinInstance", "NiSkinData",
                                           "NiSkinPartition", "BSMultiBound", "BSMultiBoundAABB", "BSMultiBoundOBB"};
    bool named = true;
    for (const char* n : NAMELESS) named &= c != n;
    std::string name = named ? qs(F<const char*>(o, 0x10)) : "-";   // +0x10 is not a name in these classes
    std::string nm = "name=" + name + " ";
    if (c == "NiNode" || c == "BSFadeNode" || c == "BSLeafAnimNode") return nm + node(o);
    if (c == "BSOrderedNode") return nm + node(o) + " asb=" + fx(o + 0x128, 4) + " static=" + hx(F<unsigned char>(o, 0x138), 2);
    if (c == "BSValueNode") return nm + node(o) + " value=" + hx(F<unsigned>(o, 0x12c), 8) + " vflags=" + hx(F<unsigned char>(o, 0x128), 2);
    if (c == "BSMultiBoundNode") return nm + node(o) + " mb=" + ref(F<char*>(o, 0x128)) + " cull=" + hx(F<unsigned>(o, 0x130), 8);
    if (c == "BSTreeNode")
        return nm + node(o) + " bones1=" + refs(F<char**>(o, 0x188), F<unsigned>(o, 0x198)) + " bones2=" +
               refs(F<char**>(o, 0x1a0), F<unsigned>(o, 0x1b0));
    if (c == "NiBillboardNode") return nm + node(o) + " mode=" + hx(F<unsigned short>(o, 0x128), 4);
    if (c == "NiSwitchNode") return nm + node(o) + " sflags=" + hx(F<unsigned short>(o, 0x128), 4) + " index=" + hx(F<unsigned>(o, 0x12c), 8);
    if (c == "BSTriShape") return nm + trishape(o);
    if (c == "BSDynamicTriShape") {
        unsigned n = F<unsigned>(o, 0x170);
        return nm + trishape(o) + " dyn=" + std::to_string(n) + " dhash=" + hashb(F<const void*>(o, 0x160), n);
    }
    if (c == "BSSubIndexTriShape") {
        std::string s = nm + trishape(o) + " segs=[";
        const char* seg = F<const char*>(o, 0x160);
        for (unsigned i = 0; seg && i < F<unsigned>(o, 0x168); ++i)
            s += (i ? "," : "") + std::to_string(F<unsigned>(seg, 0x14 * i)) + ":" + std::to_string(F<unsigned>(seg, 0x14 * i + 4));
        return s + "]";
    }
    if (c == "NiAlphaProperty")
        return nm + objnet(o) + " aflags=" + hx(F<unsigned short>(o, 0x30), 4) + " threshold=" + hx(F<unsigned char>(o, 0x32), 2);
    if (c == "BSShaderTextureSet") {
        std::string s = "name=- tex=[";
        for (int i = 0; i < 9; ++i) s += (i ? "," : "") + qs(F<const char*>(o, 0x10 + 8 * i));
        return s + "]";
    }
    if (c == "BSLightingShaderProperty") {
        const char* mat = F<const char*>(o, 0x78);
        if (!mat) return "stype=* " + nm + objnet(o) + " flags=* uv=* texset=-1 mat=*";
        typedef int (*FeatFn)(const void*);
        int feat = ((FeatFn)(*(void***)mat)[6])(mat);           // BSShaderMaterial::GetFeature
        // material parameters in file order: emissive colour (LSP +0xF0 -> 3f, kept only with shader flag 0x400000)
        // + emissive mult (LSP +0xF8), then the material's own LoadBinary fields (base sub_1415241d0 + per-feature tail)
        const char* emit = F<const char*>(o, 0xf0);
        std::string mh = "*";
        if (emit) {
            std::vector<unsigned char> b;
            put(b, emit, 12); put(b, o + 0xf8, 4);
            put(b, mat + 0x70, 4); put(b, mat + 0x80, 4); put(b, mat + 0x84, 4); put(b, mat + 0x88, 4);
            put(b, mat + 0x38, 12); put(b, mat + 0x8c, 4); put(b, mat + 0x90, 4); put(b, mat + 0x94, 4);
            switch (feat) {
            case 1: put(b, mat + 0xb0, 4); break;                                   // envmap scale
            case 5: case 6: put(b, mat + 0xa0, 12); break;                          // skin / hair tint colour
            case 7: put(b, mat + 0xa8, 8); break;                                   // parallax occ
            case 11: put(b, mat + 0xb8, 20); break;                                 // multilayer parallax
            case 14: put(b, mat + 0xa0, 16); break;                                 // sparkle snow
            case 16: put(b, mat + 0xb0, 4); put(b, mat + 0xb4, 12); put(b, mat + 0xc0, 12); break;   // eye envmap
            default: break;
            }
            mh = hashb(b.data(), b.size());
            if (getenv("NIF_DEBUG")) {
                fprintf(stderr, "mat %s:", mh.c_str());
                for (size_t i = 0; i < b.size(); ++i) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", b[i]);
                fprintf(stderr, "\n");
            }
        }
        // LinkObject hands the material to the material cache (sub_1414e8000): an equal material loaded earlier (other
        // mesh) is shared, so its texture set may be another file's object with the same paths. Then the block of this
        // file whose texture set has the same 9 paths (case-insensitive) is printed.
        std::string ts = ref(F<char*>(mat, 0x78));
        const char* tso = F<const char*>(mat, 0x78);
        if (ts == "-1" && tso) {
            for (auto& kv : index) {
                if (strcmp(class_of(kv.first), "BSShaderTextureSet")) continue;
                bool same = true;
                for (int i = 0; i < 9 && same; ++i) {
                    const char* a = F<const char*>(kv.first, 0x10 + 8 * i);
                    const char* b = F<const char*>(tso, 0x10 + 8 * i);
                    same = (!a || !*a) ? (!b || !*b) : (b && !_stricmp(a, b));
                }
                if (same && (ts == "-1" || kv.second < atoi(ts.c_str()))) ts = std::to_string(kv.second);
            }
        }
        return "stype=" + std::to_string(feat) + " " + nm + objnet(o) + " flags=" + hx(F<unsigned>(o, 0x38), 8) + ":" +
               hx(F<unsigned>(o, 0x3c), 8) + " uv=" + fx(mat + 0xc, 2) + "," + fx(mat + 0x1c, 2) + " texset=" + ts +
               " mat=" + mh;
    }
    if (c == "BSXFlags" || c == "NiIntegerExtraData") return nm + "value=" + hx(F<unsigned>(o, 0x18), 8);
    if (c == "NiStringExtraData") return nm + "value=" + qs(F<const char*>(o, 0x18));
    if (c == "NiFloatExtraData") return nm + "value=" + fx(o + 0x18, 1);
    if (c == "NiBooleanExtraData") return nm + "value=" + hx(F<unsigned char>(o, 0x18), 2);
    if (c == "NiStringsExtraData") {
        std::string s = nm + "values=[";
        const char* const* v = F<const char* const*>(o, 0x20);
        for (unsigned i = 0; v && i < F<unsigned>(o, 0x18); ++i) s += (i ? "," : "") + qs(v[i]);
        return s + "]";
    }
    if (c == "BSBehaviorGraphExtraData") return nm + "graph=" + qs(F<const char*>(o, 0x18)) + " ctlbase=" + hx(F<unsigned char>(o, 0x20), 2);
    if (c == "BSInvMarker")
        return nm + "rot=" + hx(F<unsigned short>(o, 0x1c), 4) + "," + hx(F<unsigned short>(o, 0x1e), 4) + "," +
               hx(F<unsigned short>(o, 0x20), 4) + " zoom=" + fx(o + 0x18, 1);
    if (c == "BSBound") return nm + "center=" + fx(o + 0x18, 3) + " dims=" + fx(o + 0x24, 3);
    if (c == "BSFurnitureMarkerNode") {
        std::string s = nm + "pos=[";
        const char* r = F<const char*>(o, 0x18);
        for (unsigned i = 0; r && i < F<unsigned>(o, 0x28); ++i) {
            const char* e = r + 0x14 * i;
            s += (i ? "," : "") + fx(e, 3) + "/" + fx(e + 0xc, 1) + "/" + hx(F<unsigned short>(e, 0x10), 4) + "/" +
                 hx(F<unsigned short>(e, 0x12), 4);
        }
        return s + "]";
    }
    if (c == "NiSkinInstance" || c == "BSDismemberSkinInstance") {
        const char* data = F<const char*>(o, 0x10);
        unsigned nb = data ? F<unsigned>(data, 0x58) : 0;           // the file's bone count is not kept
        std::string s = "name=- data=" + ref(data) + " part=" + ref(F<char*>(o, 0x18)) + " root=" + ref(F<char*>(o, 0x20)) +
                        " bones=" + (data ? refs(F<char**>(o, 0x28), nb) : std::string("*"));
        if (c == "BSDismemberSkinInstance") {
            s += " parts=[";
            const char* pp = F<const char*>(o, 0x90);
            for (unsigned i = 0; pp && i < F<unsigned>(o, 0x88); ++i)
                s += (i ? "," : "") + hx(F<unsigned short>(pp, 4 * i), 4) + ":" + hx(F<unsigned short>(pp, 4 * i + 2), 4);
            s += "]";
        }
        return s;
    }
    if (c == "NiSkinData") {
        unsigned nb = F<unsigned>(o, 0x58);
        const char* bones = F<const char*>(o, 0x50);
        bool hasw = false;
        for (unsigned i = 0; bones && i < nb; ++i) hasw |= F<const void*>(bones + 0x58 * i, 0x48) != NULL;
        std::vector<unsigned char> b;                                // per-bone data re-serialized in file order
        for (unsigned i = 0; bones && i < nb; ++i) {
            const char* r = bones + 0x58 * i;
            put(b, r, 0x44);
            put(b, r + 0x50, 2);
            const char* w = F<const char*>(r, 0x48);
            for (unsigned k = 0; hasw && w && k < F<unsigned short>(r, 0x50); ++k) { put(b, w + 8 * k, 2); put(b, w + 8 * k + 4, 4); }
        }
        return "name=- xform=" + fx(o + 0x18, 9) + "," + fx(o + 0x3c, 3) + "," + fx(o + 0x48, 1) + " nbones=" +
               std::to_string(nb) + " hasw=" + hx(hasw, 2) + " bhash=" + hashb(b.data(), b.size());
    }
    if (c == "NiSkinPartition") {
        unsigned np = F<unsigned>(o, 0x10);
        const char* pr = F<const char*>(o, 0x18);
        std::string s = "name=- nparts=" + std::to_string(np) + " vsize=* vdesc=* vbytes=* vhash=* parts=[";
        for (unsigned i = 0; pr && i < np; ++i) {
            const char* r = pr + 0x50 * i;
            s += (i ? "," : "") + std::to_string(F<unsigned short>(r, 0x38)) + "/" + std::to_string(F<unsigned short>(r, 0x3a)) +
                 "/" + std::to_string(F<unsigned short>(r, 0x3c)) + "/" + std::to_string(F<unsigned short>(r, 0x40));
        }
        return s + "] phash=*";
    }
    if (c == "BSMultiBound") return "name=- data=" + ref(F<char*>(o, 0x18));
    if (c == "BSMultiBoundAABB") return "name=- pos=" + fx(o + 0x1c, 3) + " ext=" + fx(o + 0x2c, 3);
    if (c == "BSMultiBoundOBB") return "name=- center=" + fx(o + 0x1c, 3) + " size=" + fx(o + 0x2c, 3) + " rot=" + fx(o + 0x40, 9);
    return nm + "?";
}

// ---------------------------------------------------------------------------------------------- one mesh
// NIF_KEEP_GOING=1: a STUB HIT or crash inside one mesh's load aborts only that mesh (SEH back here, reported as
// "LOAD STUB"/"LOAD CRASH") so one run lists every missing function of a mesh set. The engine state after an aborted
// load is not trusted (locks/ref counts), so this mode is for collecting stubs, not for validation.
static DWORD g_load_exc;
static char load_guarded(char* S, const char* path, void* bin) {
    g_load_exc = 0;
    __try {
        return sub_140fd1530(S, path, (void**)bin, NULL);
    } __except (g_load_exc = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
static void load_one(const char* path, FILE* out) {
    g_cap = Capture();
    alignas(16) static char S[0x800];
    memset(S, 0, sizeof S);
    sub_140ee3980((void**)S);
    *(void**)S = vtbl_1417eedc8;                              // BSStream
    alignas(16) static char bin[0x80];
    memset(bin, 0, sizeof bin);
    sub_140f011e0(bin, path, false, NULL);
    g_real_read = F<IOFn>(bin, 0x10);
    *(IOFn*)(bin + 0x10) = counting_read;
    void** vt = *(void***)bin;
    memcpy(g_bin_vt, vt, sizeof g_bin_vt);
    g_real_swap = (SwapFn)vt[5];
    g_bin_vt[5] = (void*)wrapped_swap;
    g_real_skip = (SkipFn)vt[2];
    g_bin_vt[2] = (void*)wrapped_skip;
    g_skipped = 0;
    *(void***)bin = g_bin_vt;
    g_cap.stream = S;
    static bool keep_going = getenv("NIF_KEEP_GOING") != NULL;
    char ok;
    size_t hits0 = scaffold::g_init_hits.size();
    if (keep_going) {
        scaffold::g_in_init = true;
        scaffold::g_cur_init = (void*)&load_one;
        ok = load_guarded(S, path, bin);
        scaffold::g_in_init = false;
        if (g_load_exc) {
            fprintf(out, "file %s LOAD %s %s\n", path, g_load_exc == scaffold::STUB_EXC ? "STUB" : "CRASH",
                    scaffold::g_init_hits.size() > hits0 ? scaffold::g_init_hits.back().c_str() : "");
            fprintf(stderr, "nif: %s: %s\n", path, scaffold::g_init_hits.size() > hits0 ? scaffold::g_init_hits.back().c_str() : "crash");
            g_cap.stream = 0;
            return;                                   // stream objects deliberately leaked
        }
    } else {
        ok = sub_140fd1530(S, path, (void**)bin, NULL);
    }
    // byte attribution: the block data ends where the footer (u32 nroots + nroots refs, read last) starts and spans
    // sum(sizes) bytes; every read inside it belongs to the block Load1 was at
    {
        unsigned endPos = F<unsigned>(bin, 8) + g_skipped, nroots = F<unsigned>(S, 0x258 + 0x14), sum = 0;
        unsigned* sz = F<unsigned*>(S, 0x238 + 8);
        for (unsigned i = 0; sz && i < F<unsigned>(S, 0x238 + 0x10); ++i) sum += sz[i];
        unsigned dataEnd = endPos - 4 - 4 * nroots, dataStart = dataEnd - sum;
        for (auto& r : g_cap.reads)
            if (r.pos >= dataStart && r.pos < dataEnd) g_cap.parsed[r.idx] += r.got;
    }
    fprintf(out, "file %s\n", path);
    if (!ok) {
        fprintf(out, "file %s LOAD FAILED %u %s\n", path, F<unsigned>(S, 0x410), S + 0x414);
    } else {
        Dumper d;
        for (size_t i = 0; i < g_cap.objs.size(); ++i) if (g_cap.objs[i]) d.index[g_cap.objs[i]] = (int)i;
        unsigned nstr = F<unsigned>(S, 0x28c);
        unsigned* sizes = F<unsigned*>(S, 0x238 + 8);
        fprintf(out, "nif 20.2.0.7 user=%u bs=%u blocks=%zu strings=%u\n", F<unsigned>(S, 0x104), F<unsigned>(S, 8),
                g_cap.objs.size(), nstr);
        for (size_t i = 0; i < g_cap.objs.size(); ++i) {
            const char* o = g_cap.objs[i];
            unsigned sz = sizes ? sizes[i] : 0;
            if (!o) { fprintf(out, "%zu ? unknown bytes=-/%u\n", i, sz); continue; }
            std::string c = class_of(o);
            fprintf(out, "%zu %s %s bytes=%u/%u\n", i, c.c_str(), d.block(o, c).c_str(), g_cap.parsed[(unsigned)i], sz);
        }
        std::string r = "roots";
        unsigned nr = F<unsigned>(S, 0x258 + 0x14);
        char** rd = F<char**>(S, 0x258 + 8);
        for (unsigned i = 0; i < F<unsigned>(S, 0x258 + 0x14) && rd; ++i) r += " " + d.ref(rd[i]);
        (void)nr;
        fprintf(out, "%s\n", r.c_str());
    }
    *(IOFn*)(bin + 0x10) = g_real_read;
    *(void***)bin = vt;
    sub_140f014c0(bin);
    g_cap.stream = 0;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: nif_list <out.txt> <mesh | @list> ...\n"); return 2; }
    setvbuf(stderr, NULL, _IONBF, 0);
    scaffold::install_crash_reporter();
    scaffold::g_tag = "nif";
    scaffold::g_before_stub_exit = [] { if (hostcov::g_sites && hostcov::g_out) hostcov::dump(); };
    if (!scaffold::run_retail_initializers()) return 1;
    scaffold::init_resource();
    scaffold::register_archive("Skyrim - Meshes0.bsa");
    scaffold::register_archive("Skyrim - Meshes1.bsa");
    std::set<std::string> keep(std::begin(STARTER), std::end(STARTER));
    if (const char* sk = getenv("NIF_SKIP")) {               // debugging: load these classes as NULL too
        std::string all(sk), t;
        for (size_t i = 0; i <= all.size(); ++i)
            if (i == all.size() || all[i] == ',') { keep.erase(t); t.clear(); } else t += all[i];
    }
    scaffold::init_nif_env(keep);
    sub_140ee5770(post_process);
    std::vector<std::string> meshes;
    for (int i = 2; i < argc; ++i) {
        if (argv[i][0] == '@') {
            FILE* l = fopen(argv[i] + 1, "r");
            char line[1024];
            while (l && fgets(line, sizeof line, l)) {
                size_t n = strcspn(line, "\r\n");
                line[n] = 0;
                if (n) meshes.push_back(line);
            }
            if (l) fclose(l);
        } else meshes.push_back(argv[i]);
    }
    FILE* out = fopen(argv[1], "w");
    if (!out) { fprintf(stderr, "cannot write %s\n", argv[1]); return 1; }
    for (auto& m : meshes) { load_one(m.c_str(), out); fflush(out); }
    fclose(out);
    printf("nif: %zu meshes\n", meshes.size());
    fflush(stdout);
    if (hostcov::g_sites && hostcov::g_out) hostcov::dump();
    _exit(0);
}
