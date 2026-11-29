# Single-file portable SASAMI2k (`SASAMI2k-portable.exe`)

One 1.6 MB executable that runs SASAMI2k 757 with **no registry entries, no
install, and no settings outside its own folder**. Copy it anywhere writable
(Desktop, USB stick, …) and run it.

```
SASAMI2k-portable.exe
SASAMI2k-portable.exe "D:\movie.avi"
SASAMI2k-portable.exe /fullscreen movie.avi     (relative paths work too)
```

## What sits beside the exe

| File | Written by | Notes |
|---|---|---|
| `SASAMI2k.ini` | the player | Settings. Created from `SASAMI2k.default.ini` on first run. Delete it to reset. |
| `SASAMI2k_Translator.ini` | the Translator | Same idea. |
| `sasami2k.m3u` | the player | Last playlist. |
| `Plugins\` (optional) | you | Winamp `dsp_*.dll` / `vid*.dll` plugins. Copied into each run. |

Nothing else is created next to it.

## How it works

The exe is a small native launcher (`launcher.c`, ~120 KB with MSVC's static CRT, no .NET or PowerShell)
with the `app\` tree appended:

```
[launcher PE] [payload] ["S2KPORT1" | u64 payload offset | u64 payload length]
payload record = u16 name length | UTF-8 name | u32 size | bytes   (name length 0 ends it)
```

Each launch:

1. unpacks the payload into a fresh `%TEMP%\SASAMI2k-run-<pid>-<tick>-<n>\`, which holds program
   files only. If `%TEMP%` cannot be used (seen with ESET blocking an unknown exe in some
   folders from writing there), it uses a hidden `.SASAMI2k-run\` folder beside the exe
   instead, and an error dialog names the Windows error code for both locations if neither works.
   The folders of earlier crashed runs are swept on the next start.
2. copies the three state files and `Plugins\` from beside the exe into it.
3. starts `sasami2k.exe` there inside a job object, passing the arguments through. Relative file
   paths are made absolute, and 8.3 paths are used so a non-ASCII user name doesn't break the ANSI player.
   Once the player's window appears, the launcher hands it the foreground, because the idle
   no-file window is a small captionless popup that otherwise ends up behind other windows.
4. waits until the player **and anything it started** (the Translator) have exited.
5. copies back any state file that changed, then deletes the run folder.

**No COM registration.** `pack.py` adds `sasami2k.exe.manifest` to the payload. This is a
[registration-free COM](https://learn.microsoft.com/windows/win32/sbscs/isolated-applications-and-side-by-side-assemblies-portal)
manifest that maps each filter CLSID to its `.ax` file:

| Module | CLSIDs |
|---|---|
| `Sasami.ax` | `{6FFBDFFE-C9CE-11D3-BBAA-52544C191AD1}` filter, `{6FFBDFFF-…11D3…}` and `{6FFBDFFF-…11DA…}` property pages |
| `Sasami4a.ax` | `{6FFBDFFE-C9CE-11DB-BBAA-52544C191AD1}` filter, `{6FFBDFFF-…11DB…}` property page |
| `Sasamiv4a.ax` | `{FD501041-8EBE-11DE-8183-00AA00577DA1}` |

The player has no embedded manifest, so Windows uses this external one as the
process-wide activation context. Its `CoCreateInstance` calls, and those made by
`OleCreatePropertyFrame`, then resolve the filters from the files beside it. No
binary in the payload is modified: the payload is byte-for-byte the `app\` tree,
plus the manifest.

Known limit: the player looks up *"Nuclei's Video for Audio"* (`Sasamiv4a.ax`) by
friendly name through the DirectShow device enumerator, which reads only the
registry. In the portable build that lookup finds nothing. Audio-only files still
play without an error (tested), but you don't get whatever that filter would have
drawn. A player patch that creates it by CLSID instead would close this gap.

## Build steps

Requirements: Python 3 on `PATH`. To recompile the launcher you also need either
mingw-w64 (`i686-w64-mingw32-gcc`, `i686-w64-mingw32-windres`; `build.cmd stub`) or
Visual Studio's x86 tools:

    vcvarsall.bat x86
    rc /fo launcher.res launcher.rc
    cl /nologo /std:c11 /O2 /W4 /MT /DUNICODE /D_UNICODE launcher.c launcher.res ^
       /Fe:SASAMI2k-launcher.exe /link /SUBSYSTEM:WINDOWS /MACHINE:X86 shell32.lib user32.lib ole32.lib

The checked-in stub was built with the MSVC command.

```
tools\portable-exe\build.cmd          rem pack app\ with the checked-in launcher stub
tools\portable-exe\build.cmd stub     rem recompile launcher.c first, then pack
```

The output is `build\portable-exe\SASAMI2k-portable.exe`. The build re-reads the result and
checks every payload file against `app\`:

```
packed 29 files (1,579,169 bytes) + stub (123,392 bytes) -> ...\SASAMI2k-portable.exe
verify: 29/29 payload files byte-identical to app (+ manifest)
```

Manual equivalent, which also works from Linux or WSL:

```
i686-w64-mingw32-windres launcher.rc -O coff -o launcher.res
i686-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -municode -mwindows -s -static \
    -o SASAMI2k-launcher.exe launcher.c launcher.res -lshell32
python pack.py --app ..\..\app --stub SASAMI2k-launcher.exe --out SASAMI2k-portable.exe
python pack.py verify SASAMI2k-portable.exe --app ..\..\app
```

`sasami2k.ico` is the player's MAINICON, regenerated with
`python pack.py icon ..\..\app\sasami2k.exe sasami2k.ico` (needs `pefile`).

`pack.py` leaves live state out of the payload (`SASAMI2k.ini`,
`SASAMI2k_Translator.ini`, `sasami2k.m3u`, logs, `*.bak`, `*.tmp`). Payload records
are sorted, so the same `app\` always gives the same payload bytes.

## Verified on Windows 11 x64 (2026-11-29)

All SASAMI2k registrations were removed from HKCU before the test (none existed in HKLM). They were restored afterwards.

* An MPEG-1/MP2 `.mpg` plays: two frames 1 s apart differ in 98.6% of pixels.
  `Sasami.ax` and `Sasami4a.ax` load from the run folder.
* A 44.1 kHz `.wav` builds its audio graph (Sasami4a + DirectSound) with no error dialog.
* Settings persist: the window position set in `SASAMI2k.ini` beside the exe is
  applied and written back on close.
* On close, the launcher exits within 0.3 s and the run folder is deleted.
* HKCU before/after diff: no CLSID, InprocServer32 or Wow6432Node keys added. Windows
  itself adds its usual per-app records (audio volume PropertyStore, the ActiveMovie
  filter cache, Explorer/UserAssist). The player does not write them.

## SmartScreen

The exe is unsigned, so Windows SmartScreen shows "Windows protected your PC" the first
time each new build is opened from Explorer. Nothing starts until **More info > Run
anyway** is clicked. Code-signing the exe is the only way to remove the prompt.
