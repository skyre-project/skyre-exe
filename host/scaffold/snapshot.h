// snapshot.h -- state snapshots of a host process in the SKCAPSNP format of tools/capture (README "Snapshot
// format"), so a host's globals can be diffed against the real game's at the same checkpoint. Scaffolding, not game
// code; the writer follows tools/capture/src/capture.cpp.
//
// The host's image is NOT laid out like retail: every non-executable section of OUR image becomes one kind-1 region
// (our RVAs). tools/capture/hostsnap.py then rebuilds retail's .data from those bytes with the link map (DAT_<va> /
// sub_<va> symbols -> retail addresses) and writes a snapshot snapdiff can compare with the retail capture.
//
//   hostsnap::write(1, "WinMain entry", "cp1_winmain.snap", nullptr);   // directory: env HOST_SNAP_DIR
#pragma once
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace hostsnap {

#pragma pack(push, 1)
struct SnapHeader {
    char magic[8];
    uint32_t version, checkpoint;
    uint64_t image_base, preferred_base;
    uint32_t size_of_image, pe_timestamp, thread_id, region_count;
    uint64_t capture_filetime;
    uint32_t pid, reserved;
};
struct RegionHeader { char name[16]; uint32_t kind, rva; uint64_t size; };
struct HeapRef { uint32_t region, offset, name_off, flags; };
#pragma pack(pop)
enum : uint32_t { RK_IMAGE = 1, RK_TLS = 2, RK_HEAPREF = 3, RK_STRINGS = 4, RK_MODULES = 5, RK_INFO = 6 };

inline uint8_t* base() { return (uint8_t*)GetModuleHandleA(NULL); }
inline IMAGE_NT_HEADERS64* nt() { return (IMAGE_NT_HEADERS64*)(base() + ((IMAGE_DOS_HEADER*)base())->e_lfanew); }
inline bool in_image(uint64_t p, uint64_t len) {
    uint64_t b = (uint64_t)base();
    return p >= b && p + len <= b + nt()->OptionalHeader.SizeOfImage && p + len >= p;
}
inline bool safe_copy(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
inline bool safe_u64(uint64_t p, uint64_t* out) { return safe_copy(out, (const void*)p, 8); }

// RTTI ".?AV..@@" of a vtable in our image: vtbl[-1] = COL, signature 1, pSelf == own RVA
inline const char* rtti_name_of_vtable(uint64_t vtbl) {
    uint64_t col = 0;
    if ((vtbl & 7) || !in_image(vtbl - 8, 8) || !safe_u64(vtbl - 8, &col) || !in_image(col, 24)) return nullptr;
    uint32_t h[6];
    if (!safe_copy(h, (void*)col, sizeof h)) return nullptr;
    if (h[0] != 1 || h[5] != (uint32_t)(col - (uint64_t)base())) return nullptr;
    uint64_t td = (uint64_t)base() + h[3];
    if (!in_image(td + 16, 4)) return nullptr;
    const char* name = (const char*)(td + 16);
    char probe[4];
    if (!safe_copy(probe, name, 4) || probe[0] != '.' || probe[1] != '?' || probe[2] != 'A') return nullptr;
    for (uint64_t i = 0; i < 512 && in_image((uint64_t)name + i, 1); ++i)
        if (name[i] == 0) return name;
    return nullptr;
}

struct MemCache {
    struct R { uint64_t lo, hi; bool ok; };
    std::vector<R> v;
    bool readable(uint64_t p) {
        auto it = std::upper_bound(v.begin(), v.end(), p, [](uint64_t a, const R& r) { return a < r.lo; });
        if (it != v.begin() && p < (it - 1)->hi) return (it - 1)->ok;
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)p, &mbi, sizeof mbi)) return false;
        DWORD pr = mbi.Protect & 0xff;
        bool ok = mbi.State == MEM_COMMIT && mbi.Type != MEM_IMAGE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                  (pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READ ||
                   pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY);
        R r{(uint64_t)mbi.BaseAddress, (uint64_t)mbi.BaseAddress + mbi.RegionSize, ok};
        v.insert(std::upper_bound(v.begin(), v.end(), r.lo, [](uint64_t a, const R& x) { return a < x.lo; }), r);
        return ok;
    }
};

struct Region { std::string name; uint32_t kind, rva; std::vector<uint8_t> data; };

inline std::string module_list() {
    std::string out;
    HMODULE mods[1024];
    DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return out;
    DWORD n = (DWORD)(need / sizeof(HMODULE)) < 1024 ? (DWORD)(need / sizeof(HMODULE)) : 1024;
    for (DWORD i = 0; i < n; ++i) {
        MODULEINFO mi;
        char p[MAX_PATH];
        if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi)) continue;
        if (!GetModuleFileNameA(mods[i], p, MAX_PATH)) continue;
        const char* bn = strrchr(p, '\\');
        char line[512];
        _snprintf_s(line, _TRUNCATE, "%016llx %08lx %s\n", (unsigned long long)mi.lpBaseOfDll, mi.SizeOfImage,
                    bn ? bn + 1 : p);
        out += line;
    }
    return out;
}

// cp: 1 = WinMain entry, 2 = first CreateWindowExA. Writes <HOST_SNAP_DIR>\<file>; no-op when the variable is unset.
inline void write(uint32_t cp, const char* label, const char* file, const char* extra_info) {
    const char* dir = getenv("HOST_SNAP_DIR");
    if (!dir) return;
    DWORD t0 = GetTickCount();
    std::vector<Region> regs;
    IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt());
    for (int i = 0; i < nt()->FileHeader.NumberOfSections; ++i, ++s) {
        if (s->Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_DISCARDABLE)) continue;
        char n[9] = {};
        memcpy(n, s->Name, 8);
        Region r{n, RK_IMAGE, s->VirtualAddress, std::vector<uint8_t>(s->Misc.VirtualSize)};
        for (size_t o = 0; o < r.data.size(); o += 0x1000) {
            size_t len = r.data.size() - o < 0x1000 ? r.data.size() - o : 0x1000;
            safe_copy(&r.data[o], base() + s->VirtualAddress + o, len);
        }
        regs.push_back(std::move(r));
    }
    auto& tdd = nt()->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (tdd.VirtualAddress && tdd.Size) {
        auto* td = (IMAGE_TLS_DIRECTORY64*)(base() + tdd.VirtualAddress);
        uint64_t tsize = td->EndAddressOfRawData - td->StartAddressOfRawData + td->SizeOfZeroFill;
        uint32_t idx = *(uint32_t*)td->AddressOfIndex;
        void** arr = (void**)__readgsqword(0x58);
        void* blk = arr ? arr[idx] : nullptr;
        if (blk) {
            Region r{"tls", RK_TLS, (uint32_t)(td->StartAddressOfRawData - (uint64_t)base()),
                     std::vector<uint8_t>((size_t)tsize)};
            safe_copy(r.data.data(), blk, (size_t)tsize);
            regs.push_back(std::move(r));
        }
    }
    std::vector<HeapRef> refs;
    std::string names;
    {
        MemCache mc;
        std::unordered_map<uint64_t, uint32_t> vt2name;
        std::unordered_map<std::string, uint32_t> name2off;
        for (size_t ri = 0; ri < regs.size(); ++ri) {
            const auto& d = regs[ri].data;
            for (size_t o = 0; o + 8 <= d.size(); o += 8) {
                uint64_t v;
                memcpy(&v, &d[o], 8);
                if (v < 0x10000 || v >= 0x7FFFFFFF0000ull || in_image(v, 1) || !mc.readable(v)) continue;
                HeapRef h{(uint32_t)ri, (uint32_t)o, 0xFFFFFFFFu, 1};
                uint64_t q0;
                if (!(v & 7) && mc.readable(v + 7) && safe_u64(v, &q0) && in_image(q0, 8)) {
                    auto it = vt2name.find(q0);
                    if (it == vt2name.end()) {
                        uint32_t off = 0xFFFFFFFFu;
                        if (const char* nm = rtti_name_of_vtable(q0)) {
                            auto jt = name2off.find(nm);
                            if (jt == name2off.end()) {
                                off = (uint32_t)names.size();
                                names += nm;
                                names.push_back(0);
                                name2off.emplace(nm, off);
                            } else {
                                off = jt->second;
                            }
                        }
                        it = vt2name.emplace(q0, off).first;
                    }
                    if (it->second != 0xFFFFFFFFu) { h.name_off = it->second; h.flags |= 2; }
                }
                refs.push_back(h);
            }
        }
    }
    std::string mods = module_list();
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    char infob[2048];
    _snprintf_s(infob, _TRUNCATE, "label=%s\nexe=%s\nproducer=host\nmain_thread=%lu\n%s", label, exe,
                GetCurrentThreadId(), extra_info ? extra_info : "");
    std::string info = infob;

    std::vector<std::pair<RegionHeader, const void*>> outs;
    auto add = [&](const char* nm, uint32_t kind, uint32_t rva, const void* p, size_t n) {
        RegionHeader h{};
        strncpy_s(h.name, nm, _TRUNCATE);
        h.kind = kind; h.rva = rva; h.size = n;
        outs.push_back({h, p});
    };
    for (auto& r : regs) add(r.name.c_str(), r.kind, r.rva, r.data.data(), r.data.size());
    add("modules", RK_MODULES, 0, mods.data(), mods.size());
    add("heapref", RK_HEAPREF, 0, refs.data(), refs.size() * sizeof(HeapRef));
    add("rttinames", RK_STRINGS, 0, names.data(), names.size());
    add("info", RK_INFO, 0, info.data(), info.size());

    SnapHeader sh{};
    memcpy(sh.magic, "SKCAPSNP", 8);
    sh.version = 1;
    sh.checkpoint = cp;
    sh.image_base = (uint64_t)base();
    sh.preferred_base = nt()->OptionalHeader.ImageBase;
    sh.size_of_image = nt()->OptionalHeader.SizeOfImage;
    sh.pe_timestamp = nt()->FileHeader.TimeDateStamp;
    sh.thread_id = GetCurrentThreadId();
    sh.region_count = (uint32_t)outs.size();
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    sh.capture_filetime = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    sh.pid = GetCurrentProcessId();

    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%s\\%s", dir, file);
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") || !f) { fprintf(stderr, "hostsnap: cannot write %s\n", path); return; }
    static const uint8_t zeros[8] = {};
    fwrite(&sh, sizeof sh, 1, f);
    for (auto& o : outs) {
        fwrite(&o.first, sizeof o.first, 1, f);
        if (o.first.size) fwrite(o.second, 1, (size_t)o.first.size, f);
        if (o.first.size & 7) fwrite(zeros, 1, 8 - (size_t)(o.first.size & 7), f);
    }
    fclose(f);
    fprintf(stderr, "hostsnap: cp%u (%s) -> %s, %zu heap refs, %lu ms\n", cp, label, path, refs.size(), GetTickCount() - t0);
}

}  // namespace hostsnap
