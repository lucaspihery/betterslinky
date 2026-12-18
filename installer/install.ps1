# BetterSlinky — one-line PowerShell injector
# ---------------------------------------------------------------------------
# Usage (run in PowerShell, Minecraft 1.7.10 / 1.8.9 open with a world loaded):
#
#   irm https://github.com/lucaspihery/betterslinky/releases/latest/download/install.ps1 | iex
#
# It downloads libslinky.dll from the latest GitHub release and injects it into
# the running Minecraft process with a remote LoadLibraryW call — the same thing
# BetterSlinky.exe does in its default mode, with no exe to download.
# ---------------------------------------------------------------------------

$ErrorActionPreference = 'Stop'

# Where to pull the DLL from. The release must publish an asset named libslinky.dll.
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

# -- 2. Download the DLL ------------------------------------------------------
$dllPath = Join-Path $env:TEMP 'libslinky.dll'
Write-Step "Downloading libslinky.dll..."
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -Uri $DllUrl -OutFile $dllPath -UseBasicParsing
} catch {
    Write-Err "Download failed: $($_.Exception.Message)"
    Write-Err "Check that the release publishes a libslinky.dll asset."
    return
}

# Basic PE / x64 sanity check.
$bytes = [IO.File]::ReadAllBytes($dllPath)
if ($bytes.Length -lt 64 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
    Write-Err "Downloaded file is not a valid DLL."
    return
}
$peOff = [BitConverter]::ToInt32($bytes, 0x3C)
$machine = [BitConverter]::ToUInt16($bytes, $peOff + 4)
if ($machine -ne 0x8664) {
    Write-Err "DLL is not 64-bit (machine 0x{0:X}). BetterSlinky needs a 64-bit Minecraft." -f $machine
    return
}
Write-Ok "DLL ready ($($bytes.Length) bytes) at $dllPath"

# -- 3. Inject via remote LoadLibraryW ----------------------------------------
Write-Step "Injecting..."

$sig = @'
using System;
using System.Runtime.InteropServices;
public static class Inj {
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr VirtualAllocEx(IntPtr h, IntPtr addr, uint size, uint type, uint protect);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] buf, uint size, out IntPtr written);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr GetModuleHandle(string name);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr GetProcAddress(IntPtr mod, string name);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr CreateRemoteThread(IntPtr h, IntPtr attr, uint stack, IntPtr start, IntPtr param, uint flags, out IntPtr tid);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool GetExitCodeThread(IntPtr h, out uint code);
    [DllImport("kernel32.dll")]
    public static extern bool CloseHandle(IntPtr h);
}
'@
Add-Type -TypeDefinition $sig

$PROCESS_ALL = 0x1FFFFF
$MEM_COMMIT_RESERVE = 0x3000
$PAGE_RW = 0x04

$h = [Inj]::OpenProcess($PROCESS_ALL, $false, [uint32]$proc.Id)
if ($h -eq [IntPtr]::Zero) {
    Write-Err "OpenProcess failed (run PowerShell as administrator if it keeps failing)."
    return
}

try {
    $pathBytes = [Text.Encoding]::Unicode.GetBytes($dllPath + "`0")
    $remote = [Inj]::VirtualAllocEx($h, [IntPtr]::Zero, [uint32]$pathBytes.Length, $MEM_COMMIT_RESERVE, $PAGE_RW)
    if ($remote -eq [IntPtr]::Zero) { Write-Err "VirtualAllocEx failed."; return }

    [IntPtr]$written = [IntPtr]::Zero
    if (-not [Inj]::WriteProcessMemory($h, $remote, $pathBytes, [uint32]$pathBytes.Length, [ref]$written)) {
        Write-Err "WriteProcessMemory failed."; return
    }

    $loadLib = [Inj]::GetProcAddress([Inj]::GetModuleHandle("kernel32.dll"), "LoadLibraryW")
    if ($loadLib -eq [IntPtr]::Zero) { Write-Err "Could not resolve LoadLibraryW."; return }

    [IntPtr]$tid = [IntPtr]::Zero
    $thread = [Inj]::CreateRemoteThread($h, [IntPtr]::Zero, 0, $loadLib, $remote, 0, [ref]$tid)
    if ($thread -eq [IntPtr]::Zero) { Write-Err "CreateRemoteThread failed."; return }

    [void][Inj]::WaitForSingleObject($thread, 20000)
    [uint32]$exit = 0
    [void][Inj]::GetExitCodeThread($thread, [ref]$exit)
    [Inj]::CloseHandle($thread) | Out-Null

    if ($exit -eq 0) {
        Write-Err "LoadLibraryW returned NULL — injection failed."
        Write-Err "Make sure the DLL matches your Minecraft (64-bit, 1.7.10 / 1.8.9)."
    } else {
        Write-Ok ("Injected! Module handle: 0x{0:X}" -f $exit)
    }
} finally {
    [Inj]::CloseHandle($h) | Out-Null
}
Write-Host ""
