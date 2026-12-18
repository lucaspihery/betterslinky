# One-line PowerShell installer

Run this in PowerShell with Minecraft (1.7.10 / 1.8.9, 64-bit) open and a world loaded:

```powershell
irm https://github.com/lucaspihery/betterslinky/releases/latest/download/install.ps1 | iex
```

It downloads `libslinky.dll` from the latest GitHub release **directly into
memory** and manually maps it into the running Minecraft process — no file is
ever written to disk and the DLL is invisible to module-list scans.

### Stealth features

- **Random base shift** — the mapped image is offset by a random number of pages
  within its allocation, so the base address is never page-aligned to the alloc
- **Per-section page protections** — `.text` gets RX, `.rdata` gets R, `.data`
  gets RW (instead of leaving everything RWX)
- **Import string scrubbing** — module and function name strings are zeroed after
  IAT resolution, along with the import/reloc/debug data-directory entries
- **PE header erasure** — the first `SizeOfHeaders` bytes are zeroed after
  DllMain returns, removing the MZ/PE signature from memory
- **Hidden thread** — uses `NtCreateThreadEx` with
  `THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER` instead of `CreateRemoteThread`

## What has to be published for the command to work

The command points at release assets, so the repo needs a **published release**
(this repo is private, so the release and its assets must be reachable by whoever
runs the command — a public repo, or a `?token=` added to the URLs). The
[`Release` workflow](../.github/workflows/release.yml) builds and uploads them
automatically when you push a version tag:

```
git tag v2.0.0
git push origin v2.0.0
```

The release must contain these assets, matching the URLs above:

- `install.ps1` — this script
- `libslinky.dll` — the client DLL the script injects

## Note on Windows Defender

`irm <url> | iex` is a common malware delivery pattern, so Defender / SmartScreen
often flags or blocks it, and may quarantine the downloaded DLL. `BetterSlinky.exe`
stays the more reliable option. If the DLL is quarantined, allow it in Defender or
use the exe.
