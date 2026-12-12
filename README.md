<div align="center">

<img src="Monosect-full-logo.png" alt="Monosect Logo" width="620" />

# MonoSect

**Split media under a size or time limit, or join compatible files on Windows.**

![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11-0078D6?style=flat-square&logo=windows&logoColor=white)
![Language](https://img.shields.io/badge/C%2B%2B-23-00599C?style=flat-square&logo=c%2B%2B&logoColor=white)
![Build](https://img.shields.io/badge/Build-CMake%20%2B%20MinGW--w64-064F8C?style=flat-square&logo=cmake&logoColor=white)
![Media](https://img.shields.io/badge/Media-FFmpeg%20(pinned)-007808?style=flat-square&logo=ffmpeg&logoColor=white)

</div>

---

## First launch

Extract the [portable ZIP](https://github.com/aryan-astra/Monosect/releases/latest)
to a writable folder. Open `Monosect.exe` with internet access so it can download
and verify FFmpeg and FFprobe. After setup, media processing works offline.

1. **Split** by dropping a file or pressing Ctrl+O. Set the limits and check
   the destination. Ctrl+Enter previews the cuts. F5 starts the job.
2. **Merge** by choosing Merge files. Add at least two compatible files in
   playback order, enter an output filename with its extension, preview the
   merge and choose Join the files.
3. **Check the results** for warnings. Keyframe cuts can overlap even when
   each part meets its limits. Esc cancels work and keeps published parts.

## Limits and verification

A 2 GiB limit means exactly 2,147,483,648 bytes. Set a duration as well to
enforce both limits. MonoSect checks each temporary file before publishing.
If it is too large or too long, the job retries or fails.

The default copies streams and cuts at available keyframes. Smart cut can
re-encode around boundaries. Full re-encode processes the whole stream.
For an additional check, enable decoding before starting a split.

**Pause** waits for the current part. **View** opens history, logs, or
resources. Watching a folder queues files for you to select and process.

## Building

Requirements: CMake ≥ 3.24, MinGW-w64 g++ with C++23 support, and a Windows 10/11
SDK for the GUI. The core, the command line harness and the unit tests build on
Linux and macOS too, which is how the engine is developed and tested.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The GUI target `Monosect` is skipped with an explanatory message on any platform
that is not Windows. Third-party libraries are fetched at configure time. Media
processing stays local. If the pinned tools are missing, the first GUI run downloads
FFmpeg; subsequent processing needs no network. Archive and executable SHA-256 pins
are shared in `resources/ffmpeg-pin.json`. After changing the pin, use a fresh build
directory or clear the `MONOSECT_FFMPEG_*` CMake cache entries.
Developer cache overrides with empty digests use trust on first use and are not
suitable for release packaging.

## Tests

CTest registers the harness safety checks when Python is available. The
real-media suite also needs FFmpeg and FFprobe on PATH at configure time.
Use `ctest --test-dir build -N` to confirm all three suites are registered.
The [media harness](tests/harness/end_to_end.py) drives the CLI and
[checks outputs independently](tests/harness/check_parts.py).

## Release candidates

Use `tools/prepare-ffmpeg.ps1 -Destination ffmpeg` to fetch and verify the pinned
tools. After building and testing, run:

```powershell
./tools/package-release.ps1 -BuildDirectory build -ToolsDirectory ffmpeg -Destination release
```

The package includes compiler runtime DLLs, upstream notices, the tool pin and a
build manifest. Packaging renders one GUI frame with compiler directories removed
from PATH; it fails if the package cannot start. Tags produce draft releases only.
Review [production readiness](docs/PRODUCTION_READINESS.md) before publishing.

Public release packages use `-OmitMediaTools`: FFmpeg is downloaded and verified
from upstream on first launch. Extract to a writable directory and allow internet
access for that initial setup. Local packages without that switch bundle the tools
and require a separate review of their redistribution obligations.

Hardware probes report available encoders; current jobs use stream copy or software
encoders. Hardware acceleration is not wired into job execution.

## Licence and credits

MonoSect's own source is **GPL-3.0-only** (SPDX). See [LICENSE](LICENSE) and
[third-party notices](THIRD_PARTY_NOTICES.md). Redistributors must review the
Corresponding Source requirements for the bundled FFmpeg and runtime libraries.


MonoSect drives FFmpeg rather than linking it. The core, the command line harness
and the unit tests build and run on Linux and macOS as well as Windows; the GUI,
the process runner and the telemetry are Windows-only and are isolated behind
the interfaces that let the rest stay portable.
