// entry.cpp -- Phase-1 linkable-shell entry point for SkyrimSE_decomp.exe.
//
// This is NOT Bethesda's entry point. Its only jobs are:
//   1. give the PE a WinMain so it links as /SUBSYSTEM:WINDOWS (matching retail
//      SkyrimSE.exe, which is WINDOWS_GUI == subsystem 2), and
//   2. reference every reconstructed sample function by address, so the linker's
//      /OPT:REF does NOT dead-strip them -- they must survive into the image for
//      the shell to prove that real reconstructed code links.
//
// The shell is not meant to RUN (the reconstructed functions are a sparse,
// unplaced subset and every unreconstructed callee is a Phase-1 stub). If launched
// it returns immediately without calling any reconstructed function.
//
// Phase 2 replaces stubs with reconstructions; this file grows its keep-list (or,
// better, the generator maintains it) so each new real function stays linked.
#include <windows.h>

// The 20 reconstructed sample functions (analysis/decomp/samples -> src/samples).
// Declared with empty parameter lists purely to take their addresses; the real
// signatures live in each sample TU. extern "C" => undecorated x64 symbols, so a
// prototype mismatch across TUs is irrelevant to the linker (we never call them).
extern "C" {
void e01(); void e02(); void e03();
void ee05(); void ee06(); void ee07();
void ne01(); void ne02(); void ne03(); void ne04(); void ne06();
void m01(); void m02(); void m03(); void m04(); void m05(); void m06();
void h01(); void h02(); void h03();
}

// Addresses of every reconstructed function. Keeping this table referenced from
// WinMain anchors all of them against /OPT:REF.
static void* const g_reconstructed[] = {
    (void*)&e01, (void*)&e02, (void*)&e03,
    (void*)&ee05, (void*)&ee06, (void*)&ee07,
    (void*)&ne01, (void*)&ne02, (void*)&ne03, (void*)&ne04, (void*)&ne06,
    (void*)&m01, (void*)&m02, (void*)&m03, (void*)&m04, (void*)&m05, (void*)&m06,
    (void*)&h01, (void*)&h02, (void*)&h03,
};

extern "C" const unsigned g_reconstructed_count =
    (unsigned)(sizeof(g_reconstructed) / sizeof(g_reconstructed[0]));

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    // Touch the table through a volatile sink so the optimizer and /OPT:REF keep
    // every reconstructed function in the image. Do not actually invoke them.
    volatile const void* sink = 0;
    for (unsigned i = 0; i < g_reconstructed_count; ++i)
        sink = g_reconstructed[i];
    (void)sink;
    return 0;
}
