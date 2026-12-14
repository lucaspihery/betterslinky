// manual_map.h — Manual-map DLL injection (x64)
// Based on TheCruZ/Simple-Manual-Map-Injector (MIT License)
// https://github.com/TheCruZ/Simple-Manual-Map-Injector
// Adapted for BetterSlinky: x64-only, integrated with betterslinky logging.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ── function pointer types ────────────────────────────────────────────────────

using f_LoadLibraryA        = HINSTANCE(WINAPI*)(const char*);
using f_GetProcAddress      = FARPROC  (WINAPI*)(HMODULE, LPCSTR);
using f_DLL_ENTRY_POINT     = BOOL     (WINAPI*)(void*, DWORD, void*);
using f_RtlAddFunctionTable = BOOL     (WINAPIV*)(PRUNTIME_FUNCTION, DWORD, DWORD64);
using f_LdrpHandleTlsData   = long     (NTAPI*)  (void*, int);

// ── data struct shared between host and shellcode ─────────────────────────────

struct MANUAL_MAPPING_DATA {
    f_LoadLibraryA        pLoadLibraryA;
    f_GetProcAddress      pGetProcAddress;
    f_RtlAddFunctionTable pRtlAddFunctionTable;
    f_LdrpHandleTlsData   pLdrpHandleTlsData;

    BYTE*     pbase;
    HINSTANCE hMod;             // set by shellcode when done; sentinel values:
                                //   0x404040 = null pData (should never happen)
                                //   0x505050 = .pdata registration failed
    DWORD     fdwReasonParam;
    LPVOID    reservedParam;
    BOOL      SEHSupport;
    BOOL      TLSSupport;

    // Replacement stub for _CxxThrowException (IAT redirect, /MD builds).
    // Hardcodes our image base so typed C++ catches resolve correctly.
    void* pCxxThrowStub;

    // Trampoline for RtlPcToFileHeader: returns pBase when called from inside
    // our mapped image, otherwise tail-calls the real ntdll function.
    // Fixes /MT builds where _CxxThrowException is statically compiled in.
    void* pRtlPcTrampoline;
};

// ── public API ────────────────────────────────────────────────────────────────

// Inject pSrcData (a full DLL image read from disk) into hProc by manual
// mapping. The DLL never goes through LoadLibrary and is not registered in
// the target's module lists.
bool ManualMapDll(
    HANDLE hProc,
    BYTE*  pSrcData,
    bool   ClearHeader            = true,
    bool   ClearNonNeededSections = true,
    bool   AdjustProtections      = true,
    bool   SEHExceptionSupport    = true,
    bool   TLSSupport             = true,
    DWORD  fdwReason              = DLL_PROCESS_ATTACH,
    LPVOID lpReserved             = nullptr);

// Position-independent shellcode executed remotely inside the target process.
// Applies relocations, fills the IAT, registers unwind tables, handles static
// TLS, and calls DllMain. Must be compiled with optimizations OFF.
void __stdcall Shellcode(MANUAL_MAPPING_DATA* pData);
