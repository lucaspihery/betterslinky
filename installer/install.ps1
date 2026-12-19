# BetterSlinky — one-line reflective PowerShell injector
# ---------------------------------------------------------------------------
# Usage (run in PowerShell, Minecraft 1.7.10 / 1.8.9 open with a world loaded):
#
#   irm https://github.com/lucaspihery/betterslinky/releases/latest/download/install.ps1 | iex
#
# Downloads libslinky.dll into memory, then asks which injection mode to use:
#   [1] Manual map  - stealth, in-memory, no file written to disk; the DLL is
#                     invisible to module-list scans (default).
#   [2] Classic     - LoadLibraryW; writes a temporary .dll to disk and loads it
#                     through the real Windows loader (DLL visible, no stealth).
# Non-interactive override: set $env:BETTERSLINKY_MODE to 'manual' or 'classic'.
#
# Stealth features (inspired by GuidedHacking-Injector):
#   - Random module-base shift within allocation
#   - Proper per-section page protections (RX/R/RW instead of RWX)
#   - Import-directory string scrubbing (names zeroed after resolution)
#   - PE header erasure post-DllMain
#   - NtCreateThreadEx with HIDE_FROM_DEBUGGER flag
# ---------------------------------------------------------------------------

$ErrorActionPreference = 'Stop'

$DllUrl = 'https://github.com/lucaspihery/betterslinky/releases/latest/download/libslinky.dll'

function Write-Step($msg) { Write-Host "[*] $msg" -ForegroundColor DarkYellow }
function Write-Ok($msg)   { Write-Host "[+] $msg" -ForegroundColor Green }
function Write-Err($msg)  { Write-Host "[-] $msg" -ForegroundColor Red }

Write-Host ""
Write-Host "  BetterSlinky" -ForegroundColor DarkYellow
Write-Host ""

# -- 1. Find Minecraft --------------------------------------------------------
Write-Step "Looking for Minecraft..."
$names = @('javaw', 'java', 'minecraft', 'minecraftlauncher')
$proc = Get-Process -ErrorAction SilentlyContinue |
    Where-Object { $names -contains $_.ProcessName } |
    Sort-Object WorkingSet64 -Descending |
    Select-Object -First 1

if (-not $proc) {
    Write-Err "Minecraft not found. Launch the game and load a world, then run the command again."
    return
}
Write-Ok "Minecraft found (PID $($proc.Id), $($proc.ProcessName).exe)"

# -- 2. Download the DLL into memory ------------------------------------------
Write-Step "Downloading libslinky.dll (in memory only)..."
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $dllBytes = (Invoke-WebRequest -Uri $DllUrl -UseBasicParsing).Content
} catch {
    Write-Err "Download failed: $($_.Exception.Message)"
    return
}
if ($dllBytes.Length -lt 64 -or $dllBytes[0] -ne 0x4D -or $dllBytes[1] -ne 0x5A) {
    Write-Err "Downloaded data is not a valid PE file."
    return
}
Write-Ok "DLL ready ($($dllBytes.Length) bytes, in memory)"

# -- 3. Choose injection mode -------------------------------------------------
# Override non-interactively with:  $env:BETTERSLINKY_MODE = 'manual' | 'classic'
$mode = $env:BETTERSLINKY_MODE
if (-not $mode) {
    Write-Host ""
    Write-Host "  Injection mode:" -ForegroundColor DarkYellow
    Write-Host "    [1] Manual map  - stealth, in-memory, nothing written to disk (default)"
    Write-Host "    [2] Classic     - LoadLibraryW, writes a temporary .dll to disk"
    try { $choice = Read-Host "  Choice [1/2]" } catch { $choice = '' }
    if ($choice) { $choice = $choice.Trim() }
    if ($choice -eq '2' -or $choice -eq 'classic') { $mode = 'classic' } else { $mode = 'manual' }
}
$mode = $mode.ToLower()

# -- 4. Reflective injection --------------------------------------------------

$injectorSrc = @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class ReflectiveInjector
{
    // ── Win32 P/Invoke ──────────────────────────────────────────────────────
    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);

    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr VirtualAllocEx(IntPtr h, IntPtr addr, uint sz, uint type, uint prot);

    [DllImport("kernel32", SetLastError = true)]
    static extern bool VirtualProtectEx(IntPtr h, IntPtr addr, uint sz, uint prot, out uint old);

    [DllImport("kernel32", SetLastError = true)]
    static extern bool VirtualFreeEx(IntPtr h, IntPtr addr, uint sz, uint type);

    [DllImport("kernel32", SetLastError = true)]
    static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] buf, uint sz, out IntPtr written);

    [DllImport("kernel32", SetLastError = true)]
    static extern uint WaitForSingleObject(IntPtr h, uint ms);

    [DllImport("kernel32", SetLastError = true)]
    static extern bool ReadProcessMemory(IntPtr h, IntPtr addr, byte[] buf, uint sz, out IntPtr rd);

    [DllImport("kernel32")]
    static extern bool CloseHandle(IntPtr h);

    [DllImport("kernel32", CharSet = CharSet.Ansi)]
    static extern IntPtr LoadLibraryA(string name);

    [DllImport("kernel32", CharSet = CharSet.Ansi)]
    static extern IntPtr GetProcAddress(IntPtr mod, string name);

    [DllImport("kernel32", EntryPoint = "GetProcAddress")]
    static extern IntPtr GetProcAddressOrd(IntPtr mod, IntPtr ordinal);

    [DllImport("kernel32", CharSet = CharSet.Ansi)]
    static extern IntPtr GetModuleHandleA(string name);

    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr CreateRemoteThread(IntPtr hProc, IntPtr attr, uint stackSize,
        IntPtr startAddr, IntPtr param, uint flags, out IntPtr threadId);

    // NtCreateThreadEx delegate for stealth thread creation
    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    delegate int NtCreateThreadExDelegate(
        out IntPtr hThread, uint access, IntPtr objAttr,
        IntPtr hProc, IntPtr startAddr, IntPtr param,
        uint flags, ulong zeroBits, ulong stackSz,
        ulong maxStackSz, IntPtr attrList);

    // ── constants ───────────────────────────────────────────────────────────
    const uint PROCESS_ALL        = 0x1FFFFF;
    const uint MEM_COMMIT_RESERVE = 0x3000;
    const uint MEM_RELEASE        = 0x8000;
    const uint PAGE_ERW           = 0x40;  // EXECUTE_READWRITE
    const uint PAGE_ER            = 0x20;  // EXECUTE_READ
    const uint PAGE_RO            = 0x02;  // READONLY
    const uint PAGE_RW            = 0x04;  // READWRITE
    const uint PAGE_NA            = 0x01;  // NOACCESS

    const uint IMAGE_SCN_MEM_EXECUTE = 0x20000000;
    const uint IMAGE_SCN_MEM_READ    = 0x40000000;
    const uint IMAGE_SCN_MEM_WRITE   = 0x80000000;

    const uint THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER = 0x4;
    const uint THREAD_ALL_ACCESS = 0x1FFFFF;

    // ── public entry point ──────────────────────────────────────────────────
    public static string Inject(byte[] dll, int pid)
    {
        // ── validate PE ─────────────────────────────────────────────────────
        if (dll.Length < 256 || dll[0] != 0x4D || dll[1] != 0x5A)
            return "ERROR: not a valid PE file";
        int lfanew      = BitConverter.ToInt32(dll, 0x3C);
        uint peSig      = BitConverter.ToUInt32(dll, lfanew);
        if (peSig != 0x4550) return "ERROR: bad PE signature";
        ushort machine  = BitConverter.ToUInt16(dll, lfanew + 4);
        if (machine != 0x8664) return "ERROR: DLL is not 64-bit";

        // ── parse PE headers ────────────────────────────────────────────────
        int    optOff       = lfanew + 24;
        ushort numSec       = BitConverter.ToUInt16(dll, lfanew + 6);
        ushort szOptHdr     = BitConverter.ToUInt16(dll, lfanew + 20);
        uint   entryRva     = R32(dll, optOff + 16);
        ulong  prefBase     = BitConverter.ToUInt64(dll, optOff + 24);
        uint   szImage      = R32(dll, optOff + 56);
        uint   szHeaders    = R32(dll, optOff + 60);

        // Data directories: each is {RVA(4), Size(4)}
        int dd = optOff + 112;
        uint importRva = R32(dll, dd + 1*8);      uint importSz = R32(dll, dd + 1*8 + 4);
        uint pdataRva  = R32(dll, dd + 3*8);       uint pdataSz  = R32(dll, dd + 3*8 + 4);
        uint relocRva  = R32(dll, dd + 5*8);       uint relocSz  = R32(dll, dd + 5*8 + 4);
        int  secOff    = lfanew + 24 + szOptHdr;

        // ── open target process ─────────────────────────────────────────────
        IntPtr hProc = OpenProcess(PROCESS_ALL, false, (uint)pid);
        if (hProc == IntPtr.Zero) return "ERROR: OpenProcess failed (run as admin?)";

        try
        {
            // ── shift module base by random offset ─────────────────────────
            var rng = new Random();
            uint shiftOffset = (uint)(rng.Next(1, 16) * 0x1000); // 1–15 pages
            uint allocSize   = szImage + shiftOffset;

            IntPtr allocBase = VirtualAllocEx(hProc, IntPtr.Zero, allocSize,
                                              MEM_COMMIT_RESERVE, PAGE_ERW);
            if (allocBase == IntPtr.Zero) return "ERROR: VirtualAllocEx failed";

            IntPtr remoteBase = new IntPtr(allocBase.ToInt64() + shiftOffset);
            ulong actualBase  = (ulong)(long)remoteBase;
            long  delta       = (long)(actualBase - prefBase);

            // ── build patched image locally ─────────────────────────────────
            byte[] img = new byte[szImage];
            int hdrCopy = (int)Math.Min(szHeaders, (uint)dll.Length);
            Array.Copy(dll, 0, img, 0, hdrCopy);

            for (int i = 0; i < numSec; i++)
            {
                int sh     = secOff + i * 40;
                uint va    = R32(dll, sh + 12);
                uint rawSz = R32(dll, sh + 16);
                uint rawOff= R32(dll, sh + 20);
                if (rawSz == 0 || rawOff == 0) continue;
                uint cpSz  = Math.Min(rawSz, (uint)dll.Length - rawOff);
                if (va + cpSz > szImage) continue;
                Array.Copy(dll, (int)rawOff, img, (int)va, (int)cpSz);
            }

            // ── apply relocations ───────────────────────────────────────────
            if (delta != 0 && relocSz > 0)
            {
                uint ro = relocRva, rEnd = relocRva + relocSz;
                while (ro + 8 <= rEnd && ro + 8 <= (uint)img.Length)
                {
                    uint bVa = R32(img, (int)ro);
                    uint bSz = R32(img, (int)ro + 4);
                    if (bSz < 8) break;
                    uint cnt = (bSz - 8) / 2;
                    for (uint j = 0; j < cnt; j++)
                    {
                        ushort e = BitConverter.ToUInt16(img, (int)ro + 8 + (int)j*2);
                        if ((e >> 12) == 10) // IMAGE_REL_BASED_DIR64
                        {
                            int p = (int)(bVa + (e & 0xFFF));
                            if (p + 8 <= img.Length)
                            {
                                ulong v = BitConverter.ToUInt64(img, p);
                                v = (ulong)((long)v + delta);
                                W64(img, p, v);
                            }
                        }
                    }
                    ro += bSz;
                }
            }

            // ── resolve imports ─────────────────────────────────────────────
            if (importSz > 0 && importRva + 20 <= (uint)img.Length)
            {
                uint io = importRva;
                while (io + 20 <= (uint)img.Length)
                {
                    uint nameRva = R32(img, (int)io + 12);
                    if (nameRva == 0) break;
                    string modName = AsciiZ(img, (int)nameRva);
                    IntPtr hMod = LoadLibraryA(modName);
                    if (hMod == IntPtr.Zero) { io += 20; continue; }

                    uint oft = R32(img, (int)io);
                    uint ft  = R32(img, (int)io + 16);
                    if (oft == 0) oft = ft;
                    uint t = oft, f = ft;
                    while (t + 8 <= (uint)img.Length && f + 8 <= (uint)img.Length)
                    {
                        ulong thunk = BitConverter.ToUInt64(img, (int)t);
                        if (thunk == 0) break;
                        IntPtr addr;
                        if ((thunk & 0x8000000000000000UL) != 0)
                            addr = GetProcAddressOrd(hMod,
                                       new IntPtr((long)(thunk & 0xFFFF)));
                        else
                            addr = GetProcAddress(hMod,
                                       AsciiZ(img, (int)thunk + 2));
                        if (addr != IntPtr.Zero)
                            W64(img, (int)f, (ulong)(long)addr);
                        t += 8; f += 8;
                    }
                    io += 20;
                }
            }

            // ── scrub import directory strings ──────────────────────────────
            // Zero out module names and function names from import directory.
            // IAT is already resolved so these strings are dead weight that
            // fingerprints the module.
            if (importSz > 0 && importRva + 20 <= (uint)img.Length)
            {
                uint io = importRva;
                while (io + 20 <= (uint)img.Length)
                {
                    uint nameRva = R32(img, (int)io + 12);
                    if (nameRva == 0) break;
                    // zero the module name string
                    ZeroAsciiZ(img, (int)nameRva);
                    W32(img, (int)io + 12, 0); // clear Name RVA

                    uint oft = R32(img, (int)io);
                    uint ft  = R32(img, (int)io + 16);
                    if (oft == 0) oft = ft;
                    uint t = oft;
                    while (t + 8 <= (uint)img.Length)
                    {
                        ulong thunk = BitConverter.ToUInt64(img, (int)t);
                        if (thunk == 0) break;
                        if ((thunk & 0x8000000000000000UL) == 0)
                        {
                            // zero the function name (skip 2-byte hint)
                            uint hintNameRva = (uint)thunk;
                            if (hintNameRva + 2 < (uint)img.Length)
                                ZeroAsciiZ(img, (int)hintNameRva + 2);
                        }
                        t += 8;
                    }
                    // clear OriginalFirstThunk and FirstThunk RVAs
                    W32(img, (int)io, 0);
                    W32(img, (int)io + 16, 0);
                    io += 20;
                }
                // zero the import data directory entry in the optional header
                int importDirOff = (lfanew + 24 + 112) + 1*8;
                W32(img, importDirOff, 0);
                W32(img, importDirOff + 4, 0);
            }

            // ── zero relocation directory entry ─────────────────────────────
            if (relocSz > 0)
            {
                int relocDirOff = (lfanew + 24 + 112) + 5*8;
                W32(img, relocDirOff, 0);
                W32(img, relocDirOff + 4, 0);
            }

            // ── zero debug directory entry ──────────────────────────────────
            {
                int debugDirOff = (lfanew + 24 + 112) + 6*8;
                W32(img, debugDirOff, 0);
                W32(img, debugDirOff + 4, 0);
            }

            // ── write image to target ───────────────────────────────────────
            IntPtr wr;
            if (!WriteProcessMemory(hProc, remoteBase, img, szImage, out wr))
            {
                VirtualFreeEx(hProc, allocBase, 0, MEM_RELEASE);
                return "ERROR: WriteProcessMemory failed";
            }

            // ── set per-section page protections ────────────────────────────
            // Headers: EXECUTE_READ
            uint oldProt;
            VirtualProtectEx(hProc, remoteBase, szHeaders, PAGE_ER, out oldProt);

            for (int i = 0; i < numSec; i++)
            {
                int sh       = secOff + i * 40;
                uint secVa   = R32(dll, sh + 12);
                uint secVSz  = R32(dll, sh + 8);  // VirtualSize
                uint secChar = R32(dll, sh + 36);  // Characteristics
                if (secVSz == 0) continue;

                uint prot = PAGE_NA;
                if ((secChar & IMAGE_SCN_MEM_EXECUTE) != 0)
                {
                    if ((secChar & IMAGE_SCN_MEM_WRITE) != 0)
                        prot = PAGE_ERW;
                    else if ((secChar & IMAGE_SCN_MEM_READ) != 0)
                        prot = PAGE_ER;
                    else
                        prot = 0x10; // PAGE_EXECUTE
                }
                else
                {
                    if ((secChar & IMAGE_SCN_MEM_WRITE) != 0)
                        prot = PAGE_RW;
                    else if ((secChar & IMAGE_SCN_MEM_READ) != 0)
                        prot = PAGE_RO;
                }

                IntPtr secAddr = new IntPtr(remoteBase.ToInt64() + secVa);
                VirtualProtectEx(hProc, secAddr, secVSz, prot, out oldProt);
            }

            // ── prepare shellcode data struct ───────────────────────────────
            //  +0x00 pBase              (8)
            //  +0x08 entrypoint_abs     (8)
            //  +0x10 pdata_addr         (8)
            //  +0x18 pdata_entries      (4)
            //  +0x1C (pad)              (4)
            //  +0x20 pRtlAddFuncTable   (8)
            //  +0x28 has_pdata          (4)
            //  total: 0x30 = 48 bytes
            byte[] data = new byte[48];
            W64(data, 0x00, actualBase);
            W64(data, 0x08, actualBase + entryRva);
            if (pdataSz > 0)
            {
                W64(data, 0x10, actualBase + pdataRva);
                W32(data, 0x18, pdataSz / 12);
                IntPtr pRtl = GetProcAddress(
                    GetModuleHandleA("kernel32.dll"), "RtlAddFunctionTable");
                if (pRtl == IntPtr.Zero)
                    pRtl = GetProcAddress(
                        GetModuleHandleA("ntdll.dll"), "RtlAddFunctionTable");
                if (pRtl != IntPtr.Zero)
                {
                    W64(data, 0x20, (ulong)(long)pRtl);
                    W32(data, 0x28, 1);
                }
            }

            // ── hand-assembled x64 shellcode (48 bytes) ─────────────────────
            byte[] code = new byte[] {
                0x53,                               // push rbx
                0x48, 0x83, 0xEC, 0x30,             // sub  rsp, 0x30
                0x48, 0x89, 0xCB,                   // mov  rbx, rcx
                0x8B, 0x43, 0x28,                   // mov  eax, [rbx+0x28]
                0x85, 0xC0,                         // test eax, eax
                0x74, 0x0D,                         // jz   skip_pdata (+13)
                0x48, 0x8B, 0x4B, 0x10,             // mov  rcx, [rbx+0x10]
                0x8B, 0x53, 0x18,                   // mov  edx, [rbx+0x18]
                0x4C, 0x8B, 0x03,                   // mov  r8,  [rbx]
                0xFF, 0x53, 0x20,                   // call [rbx+0x20]
                // skip_pdata:
                0x48, 0x8B, 0x0B,                   // mov  rcx, [rbx]
                0xBA, 0x01, 0x00, 0x00, 0x00,       // mov  edx, 1
                0x45, 0x31, 0xC0,                   // xor  r8d, r8d
                0xFF, 0x53, 0x08,                   // call [rbx+0x08]
                0x48, 0x83, 0xC4, 0x30,             // add  rsp, 0x30
                0x5B,                               // pop  rbx
                0xC3                                 // ret
            };

            uint totalSz = (uint)(data.Length + code.Length);
            IntPtr remoteSc = VirtualAllocEx(hProc, IntPtr.Zero, totalSz,
                                             MEM_COMMIT_RESERVE, PAGE_ERW);
            if (remoteSc == IntPtr.Zero)
            {
                VirtualFreeEx(hProc, allocBase, 0, MEM_RELEASE);
                return "ERROR: VirtualAllocEx for shellcode failed";
            }
            IntPtr dataPtr = remoteSc;
            IntPtr codePtr = new IntPtr(remoteSc.ToInt64() + data.Length);

            WriteProcessMemory(hProc, dataPtr, data, (uint)data.Length, out wr);
            WriteProcessMemory(hProc, codePtr, code, (uint)code.Length, out wr);

            // ── launch via NtCreateThreadEx (hidden from debugger) ──────────
            IntPtr hThread = IntPtr.Zero;
            bool usedNtCreate = false;

            IntPtr pNtCreate = GetProcAddress(
                GetModuleHandleA("ntdll.dll"), "NtCreateThreadEx");
            if (pNtCreate != IntPtr.Zero)
            {
                var ntCreate = (NtCreateThreadExDelegate)
                    Marshal.GetDelegateForFunctionPointer(
                        pNtCreate, typeof(NtCreateThreadExDelegate));
                int status = ntCreate(
                    out hThread, THREAD_ALL_ACCESS, IntPtr.Zero,
                    hProc, codePtr, dataPtr,
                    THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER,
                    0, 0, 0, IntPtr.Zero);
                if (status >= 0 && hThread != IntPtr.Zero)
                    usedNtCreate = true;
                else
                    hThread = IntPtr.Zero;
            }

            // fallback to CreateRemoteThread if NtCreateThreadEx unavailable
            if (!usedNtCreate)
            {
                IntPtr tid;
                hThread = CreateRemoteThread(hProc, IntPtr.Zero, 0,
                                             codePtr, dataPtr, 0, out tid);
            }

            if (hThread == IntPtr.Zero)
            {
                VirtualFreeEx(hProc, allocBase, 0, MEM_RELEASE);
                VirtualFreeEx(hProc, remoteSc,  0, MEM_RELEASE);
                return "ERROR: thread creation failed";
            }

            uint waitRes = WaitForSingleObject(hThread, 20000);
            CloseHandle(hThread);

            // clean up shellcode page
            VirtualFreeEx(hProc, remoteSc, 0, MEM_RELEASE);

            if (waitRes != 0)
                return "WARN: timed out waiting for DllMain";

            // ── erase PE header in target ───────────────────────────────────
            byte[] zeros = new byte[szHeaders];
            WriteProcessMemory(hProc, remoteBase, zeros, szHeaders, out wr);

            return "OK:0x" + actualBase.ToString("X");
        }
        finally { CloseHandle(hProc); }
    }

    // ── classic LoadLibraryW injection ───────────────────────────────────────
    // Requires the DLL to exist on disk. The module ends up visible in the
    // target's loaded-module list (no stealth), but goes through the real
    // Windows loader, so TLS, imports and exception data are all handled by
    // the OS. The caller passes a path to a DLL already written to disk.
    public static string InjectClassic(string dllPath, int pid)
    {
        IntPtr hProc = OpenProcess(PROCESS_ALL, false, (uint)pid);
        if (hProc == IntPtr.Zero) return "ERROR: OpenProcess failed (run as admin?)";
        try
        {
            byte[] pathBytes = Encoding.Unicode.GetBytes(dllPath + "\0");
            IntPtr remotePath = VirtualAllocEx(hProc, IntPtr.Zero,
                                   (uint)pathBytes.Length, MEM_COMMIT_RESERVE, PAGE_RW);
            if (remotePath == IntPtr.Zero) return "ERROR: VirtualAllocEx failed";

            IntPtr wr;
            if (!WriteProcessMemory(hProc, remotePath, pathBytes, (uint)pathBytes.Length, out wr))
            {
                VirtualFreeEx(hProc, remotePath, 0, MEM_RELEASE);
                return "ERROR: WriteProcessMemory failed";
            }

            IntPtr pLoadLib = GetProcAddress(
                GetModuleHandleA("kernel32.dll"), "LoadLibraryW");
            if (pLoadLib == IntPtr.Zero)
            {
                VirtualFreeEx(hProc, remotePath, 0, MEM_RELEASE);
                return "ERROR: LoadLibraryW not found";
            }

            IntPtr tid;
            IntPtr hThread = CreateRemoteThread(hProc, IntPtr.Zero, 0,
                                                pLoadLib, remotePath, 0, out tid);
            if (hThread == IntPtr.Zero)
            {
                VirtualFreeEx(hProc, remotePath, 0, MEM_RELEASE);
                return "ERROR: CreateRemoteThread failed";
            }

            uint waitRes = WaitForSingleObject(hThread, 20000);
            CloseHandle(hThread);
            VirtualFreeEx(hProc, remotePath, 0, MEM_RELEASE);

            if (waitRes != 0) return "WARN: timed out waiting for LoadLibraryW";
            return "OK:loaded";
        }
        finally { CloseHandle(hProc); }
    }

    // ── helpers ─────────────────────────────────────────────────────────────
    static uint   R32(byte[] b, int o) { return BitConverter.ToUInt32(b, o); }
    static string AsciiZ(byte[] b, int o)
    {
        int e = o;
        while (e < b.Length && b[e] != 0) e++;
        return Encoding.ASCII.GetString(b, o, e - o);
    }
    static void ZeroAsciiZ(byte[] b, int o)
    {
        while (o < b.Length && b[o] != 0) { b[o] = 0; o++; }
    }
    static void W64(byte[] b, int o, ulong v)
    { Array.Copy(BitConverter.GetBytes(v), 0, b, o, 8); }
    static void W32(byte[] b, int o, uint v)
    { Array.Copy(BitConverter.GetBytes(v), 0, b, o, 4); }
}
'@

Add-Type -TypeDefinition $injectorSrc

if ($mode -eq 'classic') {
    Write-Step "Injecting (classic LoadLibraryW)..."
    $tempPath = Join-Path $env:TEMP ("libslinky_" + [guid]::NewGuid().ToString('N') + ".dll")
    try {
        [IO.File]::WriteAllBytes($tempPath, $dllBytes)
    } catch {
        Write-Err "Could not write temp DLL: $($_.Exception.Message)"
        return
    }
    Write-Ok "DLL written to $tempPath"
    $result = [ReflectiveInjector]::InjectClassic($tempPath, $proc.Id)
} else {
    Write-Step "Injecting (manual map, stealth mode)..."
    $result = [ReflectiveInjector]::Inject($dllBytes, $proc.Id)
}

if ($result.StartsWith("OK:")) {
    if ($mode -eq 'classic') {
        Write-Ok "Injected via LoadLibraryW (DLL visible in module list; temp file stays while the game runs)"
    } else {
        Write-Ok "Injected at $($result.Substring(3)) (stealth: header erased, pages locked, thread hidden)"
    }
} elseif ($result.StartsWith("WARN:")) {
    Write-Err $result.Substring(5)
} else {
    Write-Err $result.Substring(6)
}
Write-Host ""
