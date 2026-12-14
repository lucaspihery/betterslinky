// manual_map.cpp — Manual-map DLL injection implementation (x64)
// Based on TheCruZ/Simple-Manual-Map-Injector (MIT License)
// https://github.com/TheCruZ/Simple-Manual-Map-Injector
// Adapted for BetterSlinky: x64-only, uses betterslinky's log functions.

#include "manual_map.h"
#include "pattern.h"

// Forward-declared from betterslinky-inject.cpp
extern void log_ok  (const char* fmt, ...);
extern void log_info(const char* fmt, ...);
extern void log_warn(const char* fmt, ...);
extern void log_err (const char* fmt, ...);

// ── relocation helpers ────────────────────────────────────────────────────────

#define RELOC_FLAG64(rel) (((rel) >> 0x0C) == IMAGE_REL_BASED_DIR64)

// ── ManualMapDll ──────────────────────────────────────────────────────────────

bool ManualMapDll(HANDLE hProc, BYTE* pSrcData,
    bool ClearHeader, bool ClearNonNeededSections, bool AdjustProtections,
    bool SEHExceptionSupport, bool TLSSupport,
    DWORD fdwReason, LPVOID lpReserved)
{
    // ── validate PE headers ───────────────────────────────────────────────────

    if (reinterpret_cast<IMAGE_DOS_HEADER*>(pSrcData)->e_magic != IMAGE_DOS_SIGNATURE) {
        log_err("ManualMap: invalid file (bad MZ signature)");
        return false;
    }

    auto* pNtHdr  = reinterpret_cast<IMAGE_NT_HEADERS*>(
        pSrcData + reinterpret_cast<IMAGE_DOS_HEADER*>(pSrcData)->e_lfanew);
    auto* pOptHdr  = &pNtHdr->OptionalHeader;
    auto* pFileHdr = &pNtHdr->FileHeader;

    if (pFileHdr->Machine != IMAGE_FILE_MACHINE_AMD64) {
        log_err("ManualMap: DLL is not x64 (machine 0x%X)", pFileHdr->Machine);
        return false;
    }
    log_info("ManualMap: PE validated (x64, SizeOfImage 0x%X)", pOptHdr->SizeOfImage);

    // ── allocate image memory in target ───────────────────────────────────────

    auto* pTargetBase = reinterpret_cast<BYTE*>(
        VirtualAllocEx(hProc, nullptr, pOptHdr->SizeOfImage,
                       MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!pTargetBase) {
        log_err("ManualMap: VirtualAllocEx failed (error %lu)", (unsigned long)GetLastError());
        return false;
    }
    DWORD oldProt = 0;
    VirtualProtectEx(hProc, pTargetBase, pOptHdr->SizeOfImage, PAGE_EXECUTE_READWRITE, &oldProt);
    log_info("ManualMap: image allocated at %p", pTargetBase);

    // ── build mapping data ────────────────────────────────────────────────────

    MANUAL_MAPPING_DATA data = {};
    data.pLoadLibraryA        = LoadLibraryA;
    data.pGetProcAddress      = GetProcAddress;
    data.pRtlAddFunctionTable = (f_RtlAddFunctionTable)RtlAddFunctionTable;

    // Pattern-scan ntdll for LdrpHandleTlsData (needed for static TLS)
    if (HMODULE hNtdll = GetModuleHandleA("ntdll.dll")) {
        DWORD64 hit = Pattern::ScanPatternInSection(
            hNtdll, ".text", "44 8D ? 09 [5-24] B2 01 48 8B ? 30 E8");
        if (hit) {
            DWORD64 padHit = Pattern::ScanBackward(hit - 0x400, 0x400, "CC CC CC");
            if (padHit) {
                BYTE* p = (BYTE*)padHit;
                while (*p == 0xCC) ++p;
                data.pLdrpHandleTlsData = (f_LdrpHandleTlsData)p;
                log_info("ManualMap: LdrpHandleTlsData resolved at %p", p);
            }
        }
        if (!data.pLdrpHandleTlsData)
            log_warn("ManualMap: LdrpHandleTlsData not found — static TLS unavailable");
    }

    data.pbase          = pTargetBase;
    data.fdwReasonParam = fdwReason;
    data.reservedParam  = lpReserved;
    data.SEHSupport     = SEHExceptionSupport;
    data.TLSSupport     = TLSSupport;

    // ── _CxxThrowException replacement stub ──────────────────────────────────
    // Needed so that typed C++ catches work inside a manually-mapped DLL.
    // The real _CxxThrowException calls RtlPcToFileHeader to find its image
    // base; that API can't locate us, returns null, and RTTI breaks.
    // Our stub hardcodes pTargetBase and calls RaiseException directly.

    if (SEHExceptionSupport) {
        FARPROC pRaiseEx = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "RaiseException");
        void* stubMem = pRaiseEx
            ? VirtualAllocEx(hProc, nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)
            : nullptr;

        if (!stubMem) {
            log_warn("ManualMap: cannot allocate CxxThrow stub — typed catches may fail");
        } else {
            // Page layout:
            //   0x000: stub code  (79 bytes)
            //   0x080: UNWIND_INFO (8 bytes)
            //   0x0A0: RUNTIME_FUNCTION (12 bytes)
            BYTE blob[0xB0] = {};
            BYTE stub[] = {
                0x48, 0x83, 0xEC, 0x48,                         // sub  rsp, 0x48
                0xC7, 0x44, 0x24, 0x20, 0x20, 0x05, 0x93, 0x19, // mov  [rsp+0x20], EH_MAGIC
                0xC7, 0x44, 0x24, 0x24, 0x00, 0x00, 0x00, 0x00, // mov  [rsp+0x24], 0
                0x48, 0x89, 0x4C, 0x24, 0x28,                   // mov  [rsp+0x28], rcx (obj)
                0x48, 0x89, 0x54, 0x24, 0x30,                   // mov  [rsp+0x30], rdx (ThrowInfo)
                0x48, 0xB8, 0,0,0,0,0,0,0,0,                    // movabs rax, IMAGE_BASE (patch @32)
                0x48, 0x89, 0x44, 0x24, 0x38,                   // mov  [rsp+0x38], rax (param[3])
                0xB9, 0x63, 0x73, 0x6D, 0xE0,                   // mov  ecx, 0xE06D7363
                0xBA, 0x01, 0x00, 0x00, 0x00,                   // mov  edx, 1 (NONCONTINUABLE)
                0x41, 0xB8, 0x04, 0x00, 0x00, 0x00,             // mov  r8d, 4
                0x4C, 0x8D, 0x4C, 0x24, 0x20,                   // lea  r9, [rsp+0x20]
                0x48, 0xB8, 0,0,0,0,0,0,0,0,                    // movabs rax, RaiseException (patch @68)
                0xFF, 0xD0,                                      // call rax
                0xCC,                                            // int3 (unreachable)
            };
            ULONG_PTR imgBase = (ULONG_PTR)pTargetBase;
            ULONG_PTR raiseAddr = (ULONG_PTR)pRaiseEx;
            memcpy(stub + 32, &imgBase,   8);
            memcpy(stub + 68, &raiseAddr, 8);
            memcpy(blob,       stub,      sizeof(stub));

            // UNWIND_INFO at 0x80
            blob[0x80] = 0x01; blob[0x81] = 0x04; blob[0x82] = 0x01; blob[0x83] = 0x00;
            blob[0x84] = 0x04; blob[0x85] = 0x82;

            // RUNTIME_FUNCTION at 0xA0
            DWORD begin = 0, end = (DWORD)sizeof(stub), unwind = 0x80;
            memcpy(blob + 0xA0, &begin,  4);
            memcpy(blob + 0xA4, &end,    4);
            memcpy(blob + 0xA8, &unwind, 4);

            if (WriteProcessMemory(hProc, stubMem, blob, sizeof(blob), nullptr))
                data.pCxxThrowStub = stubMem;
            else
                log_warn("ManualMap: cannot write CxxThrow stub");
        }

        // RtlPcToFileHeader trampoline: when called from inside our image,
        // returns pBase; otherwise forwards to the real ntdll function.
        FARPROC pOrigRtlPc = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlPcToFileHeader");
        if (pOrigRtlPc) {
            void* trMem = VirtualAllocEx(hProc, nullptr, 0x1000,
                                         MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (trMem) {
                BYTE tr[0x40] = {};
                BYTE code[] = {
                    0x48, 0xB8, 0,0,0,0,0,0,0,0,  // movabs rax, pBase
                    0x48, 0x39, 0xC1,              // cmp rcx, rax
                    0x72, 0x18,                    // jb not_ours
                    0x49, 0xB8, 0,0,0,0,0,0,0,0,  // movabs r8, pBase_end
                    0x4C, 0x39, 0xC1,              // cmp rcx, r8
                    0x73, 0x09,                    // jae not_ours
                    0x48, 0x85, 0xD2,              // test rdx, rdx
                    0x74, 0x03,                    // jz ret
                    0x48, 0x89, 0x02,              // mov [rdx], rax
                    0xC3,                          // ret
                    // not_ours:
                    0x48, 0xB8, 0,0,0,0,0,0,0,0,  // movabs rax, pOrigRtlPc
                    0xFF, 0xE0,                    // jmp rax
                };
                ULONG_PTR base    = (ULONG_PTR)pTargetBase;
                ULONG_PTR baseEnd = base + pOptHdr->SizeOfImage;
                ULONG_PTR orig    = (ULONG_PTR)pOrigRtlPc;
                memcpy(code + 2,    &base,    8);
                memcpy(code + 0x11, &baseEnd, 8);
                memcpy(code + 0x29, &orig,    8);
                memcpy(tr, code, sizeof(code));
                if (WriteProcessMemory(hProc, trMem, tr, sizeof(tr), nullptr))
                    data.pRtlPcTrampoline = trMem;
                else
                    log_warn("ManualMap: cannot write RtlPcToFileHeader trampoline");
            }
        }
    }

    // ── copy PE header + sections ─────────────────────────────────────────────

    if (!WriteProcessMemory(hProc, pTargetBase, pSrcData, 0x1000, nullptr)) {
        log_err("ManualMap: cannot write PE header (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(hProc, pTargetBase, 0, MEM_RELEASE);
        return false;
    }

    auto* pSec = IMAGE_FIRST_SECTION(pNtHdr);
    for (UINT i = 0; i < pFileHdr->NumberOfSections; ++i, ++pSec) {
        if (!pSec->SizeOfRawData) continue;
        if (!WriteProcessMemory(hProc, pTargetBase + pSec->VirtualAddress,
                                pSrcData + pSec->PointerToRawData,
                                pSec->SizeOfRawData, nullptr)) {
            log_err("ManualMap: cannot write section %s (error %lu)",
                    (char*)pSec->Name, (unsigned long)GetLastError());
            VirtualFreeEx(hProc, pTargetBase, 0, MEM_RELEASE);
            return false;
        }
    }
    log_ok("ManualMap: sections mapped");

    // ── write mapping data and shellcode ──────────────────────────────────────

    auto* pMappingData = reinterpret_cast<BYTE*>(
        VirtualAllocEx(hProc, nullptr, sizeof(MANUAL_MAPPING_DATA),
                       MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!pMappingData || !WriteProcessMemory(hProc, pMappingData, &data, sizeof(data), nullptr)) {
        log_err("ManualMap: cannot write mapping data (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(hProc, pTargetBase, 0, MEM_RELEASE);
        if (pMappingData) VirtualFreeEx(hProc, pMappingData, 0, MEM_RELEASE);
        return false;
    }

    void* pShellcode = VirtualAllocEx(hProc, nullptr, 0x1000,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!pShellcode || !WriteProcessMemory(hProc, pShellcode, Shellcode, 0x1000, nullptr)) {
        log_err("ManualMap: cannot write shellcode (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(hProc, pTargetBase,    0, MEM_RELEASE);
        VirtualFreeEx(hProc, pMappingData,   0, MEM_RELEASE);
        if (pShellcode) VirtualFreeEx(hProc, pShellcode, 0, MEM_RELEASE);
        return false;
    }
    log_info("ManualMap: shellcode at %p", pShellcode);

    // ── launch shellcode in target ────────────────────────────────────────────

    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(pShellcode), pMappingData, 0, nullptr);
    if (!hThread) {
        log_err("ManualMap: CreateRemoteThread failed (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(hProc, pTargetBase,  0, MEM_RELEASE);
        VirtualFreeEx(hProc, pMappingData, 0, MEM_RELEASE);
        VirtualFreeEx(hProc, pShellcode,   0, MEM_RELEASE);
        return false;
    }
    CloseHandle(hThread);
    log_ok("ManualMap: shellcode thread started — waiting for DllMain...");

    // ── poll until shellcode sets hMod ────────────────────────────────────────

    const DWORD kTimeout = 30000;
    DWORD tStart = GetTickCount();
    HINSTANCE hCheck = nullptr;
    while (!hCheck) {
        DWORD exitCode = 0;
        GetExitCodeProcess(hProc, &exitCode);
        if (exitCode != STILL_ACTIVE) {
            log_err("ManualMap: target process crashed (exit 0x%08lX)", (unsigned long)exitCode);
            return false;
        }
        if (GetTickCount() - tStart > kTimeout) {
            log_err("ManualMap: timed out after %lu ms (DllMain may be hung)", (unsigned long)kTimeout);
            return false;
        }
        MANUAL_MAPPING_DATA checked = {};
        ReadProcessMemory(hProc, pMappingData, &checked, sizeof(checked), nullptr);
        hCheck = checked.hMod;
        if (hCheck == (HINSTANCE)0x404040) {
            log_err("ManualMap: shellcode received null pData");
            VirtualFreeEx(hProc, pTargetBase,  0, MEM_RELEASE);
            VirtualFreeEx(hProc, pMappingData, 0, MEM_RELEASE);
            VirtualFreeEx(hProc, pShellcode,   0, MEM_RELEASE);
            return false;
        }
        if (hCheck == (HINSTANCE)0x505050)
            log_warn("ManualMap: .pdata registration failed — C++ exceptions may not unwind correctly");
        Sleep(10);
    }

    // ── post-load cleanup ─────────────────────────────────────────────────────

    BYTE* zero = (BYTE*)calloc(1, 1024 * 1024 * 20);
    if (zero) {
        if (ClearHeader)
            WriteProcessMemory(hProc, pTargetBase, zero, 0x1000, nullptr);

        if (ClearNonNeededSections) {
            pSec = IMAGE_FIRST_SECTION(pNtHdr);
            for (UINT i = 0; i < pFileHdr->NumberOfSections; ++i, ++pSec) {
                if (!pSec->Misc.VirtualSize) continue;
                bool clear = strcmp((char*)pSec->Name, ".rsrc")  == 0 ||
                             strcmp((char*)pSec->Name, ".reloc") == 0 ||
                             (!SEHExceptionSupport && strcmp((char*)pSec->Name, ".pdata") == 0);
                if (clear)
                    WriteProcessMemory(hProc, pTargetBase + pSec->VirtualAddress,
                                       zero, pSec->Misc.VirtualSize, nullptr);
            }
        }

        if (AdjustProtections) {
            pSec = IMAGE_FIRST_SECTION(pNtHdr);
            for (UINT i = 0; i < pFileHdr->NumberOfSections; ++i, ++pSec) {
                if (!pSec->Misc.VirtualSize) continue;
                DWORD newProt = PAGE_READONLY;
                if (pSec->Characteristics & IMAGE_SCN_MEM_WRITE)   newProt = PAGE_READWRITE;
                else if (pSec->Characteristics & IMAGE_SCN_MEM_EXECUTE) newProt = PAGE_EXECUTE_READ;
                DWORD old = 0;
                VirtualProtectEx(hProc, pTargetBase + pSec->VirtualAddress,
                                 pSec->Misc.VirtualSize, newProt, &old);
            }
            DWORD old = 0;
            VirtualProtectEx(hProc, pTargetBase,
                             IMAGE_FIRST_SECTION(pNtHdr)->VirtualAddress, PAGE_READONLY, &old);
        }

        WriteProcessMemory(hProc, pShellcode,   zero, 0x1000, nullptr);
        free(zero);
    }

    VirtualFreeEx(hProc, pShellcode,   0, MEM_RELEASE);
    VirtualFreeEx(hProc, pMappingData, 0, MEM_RELEASE);

    log_ok("ManualMap: injection complete, image base %p", pTargetBase);
    return true;
}

// ── Shellcode — runs inside the target process ────────────────────────────────
// Position-independent: no string literals, no global data references.
// Compiled with optimizations OFF so the compiler can't reorder or hoist.

#pragma clang optimize off

__declspec(safebuffers)
void __stdcall Shellcode(MANUAL_MAPPING_DATA* pData) {
    if (!pData) {
        pData->hMod = (HINSTANCE)0x404040;
        return;
    }

    BYTE* pBase = pData->pbase;
    auto* pOpt  = &reinterpret_cast<IMAGE_NT_HEADERS*>(
        pBase + reinterpret_cast<IMAGE_DOS_HEADER*>((uintptr_t)pBase)->e_lfanew)->OptionalHeader;

    auto _LoadLibraryA        = pData->pLoadLibraryA;
    auto _GetProcAddress      = pData->pGetProcAddress;
    auto _RtlAddFunctionTable = pData->pRtlAddFunctionTable;
    auto _DllMain = reinterpret_cast<f_DLL_ENTRY_POINT>(pBase + pOpt->AddressOfEntryPoint);

    // ── relocations ───────────────────────────────────────────────────────────

    BYTE* delta = pBase - pOpt->ImageBase;
    if (delta && pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size) {
        auto* reloc    = reinterpret_cast<IMAGE_BASE_RELOCATION*>(
            pBase + pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress);
        auto* relocEnd = reinterpret_cast<IMAGE_BASE_RELOCATION*>(
            (uintptr_t)reloc + pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size);

        while (reloc < relocEnd && reloc->SizeOfBlock) {
            UINT  count = (reloc->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
            WORD* info  = reinterpret_cast<WORD*>(reloc + 1);
            for (UINT i = 0; i < count; ++i, ++info) {
                if (RELOC_FLAG64(*info)) {
                    auto* patch = reinterpret_cast<UINT_PTR*>(
                        pBase + reloc->VirtualAddress + (*info & 0xFFF));
                    *patch += reinterpret_cast<UINT_PTR>(delta);
                }
            }
            reloc = reinterpret_cast<IMAGE_BASE_RELOCATION*>((BYTE*)reloc + reloc->SizeOfBlock);
        }
    }

    // ── import resolution ─────────────────────────────────────────────────────

    if (pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size) {
        auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
            pBase + pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
        while (imp->Name) {
            char*     szMod  = reinterpret_cast<char*>(pBase + imp->Name);
            HINSTANCE hDll   = _LoadLibraryA(szMod);
            ULONG_PTR* thunk = reinterpret_cast<ULONG_PTR*>(pBase + imp->OriginalFirstThunk);
            ULONG_PTR* func  = reinterpret_cast<ULONG_PTR*>(pBase + imp->FirstThunk);
            if (!imp->OriginalFirstThunk) thunk = func;

            for (; *thunk; ++thunk, ++func) {
                if (IMAGE_SNAP_BY_ORDINAL(*thunk)) {
                    *func = (ULONG_PTR)_GetProcAddress(hDll, (char*)(*thunk & 0xFFFF));
                } else {
                    auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(pBase + *thunk);
                    const char* n = byName->Name;

                    // Redirect _CxxThrowException to our stub (char-by-char to
                    // avoid any .rdata reference from the injector process).
                    bool isCxxThrow =
                        pData->pCxxThrowStub &&
                        n[0]=='_' && n[1]=='C' && n[2]=='x' && n[3]=='x' &&
                        n[4]=='T' && n[5]=='h' && n[6]=='r' && n[7]=='o' &&
                        n[8]=='w' && n[9]=='E' && n[10]=='x' && n[11]=='c' &&
                        n[12]=='e' && n[13]=='p' && n[14]=='t' && n[15]=='i' &&
                        n[16]=='o' && n[17]=='n' && n[18]=='\0';

                    bool isRtlPc =
                        pData->pRtlPcTrampoline &&
                        n[0]=='R' && n[1]=='t' && n[2]=='l' && n[3]=='P' &&
                        n[4]=='c' && n[5]=='T' && n[6]=='o' && n[7]=='F' &&
                        n[8]=='i' && n[9]=='l' && n[10]=='e' && n[11]=='H' &&
                        n[12]=='e' && n[13]=='a' && n[14]=='d' && n[15]=='e' &&
                        n[16]=='r' && n[17]=='\0';

                    if      (isCxxThrow) *func = (ULONG_PTR)pData->pCxxThrowStub;
                    else if (isRtlPc)    *func = (ULONG_PTR)pData->pRtlPcTrampoline;
                    else                 *func = (ULONG_PTR)_GetProcAddress(hDll, n);
                }
            }
            ++imp;
        }
    }

    // ── register .pdata (must happen before any DLL code, including TLS) ──────

    bool ehFailed = false;
    if (pData->SEHSupport) {
        auto& excep = pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (excep.Size) {
            if (!_RtlAddFunctionTable(
                    reinterpret_cast<IMAGE_RUNTIME_FUNCTION_ENTRY*>(pBase + excep.VirtualAddress),
                    excep.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY), (DWORD64)pBase))
                ehFailed = true;
        }
        if (pData->pCxxThrowStub) {
            BYTE* sb = static_cast<BYTE*>(pData->pCxxThrowStub);
            _RtlAddFunctionTable(
                reinterpret_cast<IMAGE_RUNTIME_FUNCTION_ENTRY*>(sb + 0xA0),
                1, (DWORD64)sb);
        }
    }

    // ── static TLS ────────────────────────────────────────────────────────────

    if (pData->TLSSupport &&
        pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size &&
        pData->pLdrpHandleTlsData)
    {
        auto* pTLS = reinterpret_cast<IMAGE_TLS_DIRECTORY*>(
            pBase + pOpt->DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress);

        BYTE fakeEntry[0x200];
        for (int i = 0; i < 0x200; ++i) fakeEntry[i] = 0;
        *(void**)(fakeEntry + 0x30)  = pBase;
        *(DWORD*)(fakeEntry + 0x40)  = pOpt->SizeOfImage;
        pData->pLdrpHandleTlsData(fakeEntry, 1);

        auto* cb = reinterpret_cast<PIMAGE_TLS_CALLBACK*>(pTLS->AddressOfCallBacks);
        for (; cb && *cb; ++cb)
            (*cb)(pBase, DLL_PROCESS_ATTACH, nullptr);
    }

    // ── call DllMain ──────────────────────────────────────────────────────────

    _DllMain(pBase, pData->fdwReasonParam, pData->reservedParam);

    pData->hMod = ehFailed
        ? reinterpret_cast<HINSTANCE>(0x505050)
        : reinterpret_cast<HINSTANCE>(pBase);
}

#pragma clang optimize on
