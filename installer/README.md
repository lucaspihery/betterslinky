# One-line PowerShell installer

Run this in PowerShell with Minecraft (1.7.10 / 1.8.9, 64-bit) open and a world loaded:

```powershell
irm https://github.com/lucaspihery/betterslinky/releases/latest/download/install.ps1 | iex
```

It downloads `libslinky.dll` from the latest GitHub release into `%TEMP%` and
injects it into the running Minecraft process with a remote `LoadLibraryW` call
— the same thing `BetterSlinky.exe` does in its default mode, but with no exe to
download.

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
