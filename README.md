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

## MonoSect 3.1.0 for Windows x64

When published, the Windows downloads are on the [Releases page](https://github.com/aryan-astra/Monosect/releases).

| Download | How to use it | Updates |
| --- | --- | --- |
| `MonoSect.Desktop-win-x64-Setup.exe` | Install for your Windows account | Automatic by default |
| `Monosect-3.1.0-portable.zip` | Extract the whole folder to a writable location and run `MonoSect\MonoSect.exe` | Automatic by default |

If your older portable edition updates manually, switch to the new ZIP or
Setup once. Keep any output files from your old folder. Both editions default
to `Videos\MonoSect` and share the tools in `%LOCALAPPDATA%\MonoSect\tools`.
Job history stays in `%LOCALAPPDATA%\MonoSect`. Keep your media outside the
installation and extracted folders so an update can safely replace the app.

Both editions built from this revision check for the pinned FFmpeg and FFprobe
on startup. If a tool is missing or damaged, MonoSect uses the Windows curl client
to fetch the archive over HTTPS, with WinHTTP for systems without curl. It checks
the archive and each replacement against the built-in SHA-256 values. If setup
fails, use **Retry** or locate the matching pair on disk. After setup, you can
split and merge offline. Files and job history stay on your computer.

## Split or merge a file

1. **Split** by dropping a file or pressing Ctrl+O. Set the limits and check
   the destination. Ctrl+Enter previews the cuts. F5 starts the job.
2. **Merge** by adding compatible files in playback order. Select a row and
   use **Up** or **Down** to adjust it. Check the suggested name and folder,
   choose **Check compatibility**, then **Merge files**. After a verified
   split, **Merge these parts** fills an empty queue in the original order.
3. **Check the results** for warnings. Audio packets can extend past a cut.
   A duration difference alone cannot establish a gap or duplicated content.
   Esc cancels an active task. Closing the window asks before canceling.

**Technical** shows stream details, cut decisions and the log. Select a
segment in the timeline to see the requested and actual cut times. For example, a 3-second limit
with keyframes every 2 seconds can give you a cut 1 second early. The results
table shows measured sizes and opens the folder used for that job.

Controls and panels use short transitions that follow the Windows animation
setting. Progress counts update immediately. The log draws only visible
entries, and **Copy** includes the full retained log. For long split jobs,
the planner sorts potential cut positions once per planning pass.

## Updates

Setup and the 3.1 portable ZIP check the [latest published stable release](https://github.com/aryan-astra/Monosect/releases/latest)
at startup and every six hours. Velopack sends the package ID, current version
and a random installation ID to GitHub. The footer reports download progress
and when a verified update is ready. Click the status or open **… → About and
updates** to check manually, opt out, or choose **Close and install**.
A manual check also downloads a newer version. The update applies when the
last copy closes. Start MonoSect again when you are ready.

Publish the full Windows package and `releases.win-x64.json` together in
the stable release marked **Latest**. A draft, prerelease or push to a
branch leaves installed clients unchanged. See [Windows release notes and
validation](docs/Windows-3.1.md) for the update contract and test procedure.

## Limits and verification

A 2 GiB limit means exactly 2,147,483,648 bytes. Set a duration as well to
enforce both limits. MonoSect checks each temporary file before publishing.
If it is too large or too long, the job retries or fails.

The default copies streams and cuts at available keyframes. Smart cut can
re-encode around boundaries. Full re-encode processes the whole stream.
For an additional check, enable **Full decode check** before starting a split.
MonoSect then decodes every video and audio track. On a merge the same
option additionally compares the decoded video frames with the inputs in order.

**Pause** waits for the current part. **… → View** opens history, logs, or
resources. Watching a folder queues files for you to select and process.

## Build and test

Use CMake 3.24 or later, Ninja, MinGW-w64 g++ with C++23 support and a
Windows 10 or 11 SDK. The installer build also uses the pinned Velopack
1.2.161 native SDK. Without `-DMONOSECT_BUILD_INSTALLER=ON`, the GUI
is a plain development build with manual updates.
The core, CLI and unit tests also build on Linux and macOS.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMONOSECT_STRICT_WARNINGS=ON -DMONOSECT_BUILD_INSTALLER=ON
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

Use `ctest --test-dir build -N` to inspect the registered tests. Python is
required for the harness checks. Have FFmpeg and FFprobe on PATH at configure
time for the [real media suite](tests/harness/end_to_end.py), which
[checks outputs independently](tests/harness/check_parts.py). The installed
build adds offline update tests for damaged packages, version checks, changed
files and concurrent windows.

### Local standalone EXE

To build a single EXE that works on first launch without a connection, point
CMake at a folder with both pinned tools. A working installation already has
them in the folder below. Alternatively, use the output of `prepare-ffmpeg.ps1`.

```powershell
cmake -S . -B build -G Ninja "-DMONOSECT_OFFLINE_TOOLS=$env:LOCALAPPDATA/MonoSect/tools"
cmake --build build --target MonosectOffline -j 4
ctest --test-dir build -R monosect-offline-startup --output-on-failure
```

Run `build\offline\Monosect.exe`. This target embeds the artwork and both
tools. It restores missing or damaged tools in `%LOCALAPPDATA%\MonoSect\tools`
and uses the installed edition's output location. Updates are manual. This
local target is excluded from public release packages.

To test the plain GUI’s first launch and the real download, use
`./tools/test-first-run.ps1 -BuildDirectory build -Destination build/first-run`
with a new destination and an internet connection. It runs the hidden GUI
without preloading any tools, then checks both installed files.

## Package a release

With PowerShell 7.4 or later and the .NET 8 runtime, choose an unused
destination for the package stages. These commands match the public content.

```powershell
./tools/prepare-ffmpeg.ps1 -Destination ffmpeg
./tools/package-release.ps1 -BuildDirectory build -ToolsDirectory ffmpeg -Destination release -OmitMediaTools -IncludeInstaller
```

For offline packaging, supply the verified native SDK ZIP to CMake with
`-DMONOSECT_VELOPACK_ARCHIVE=<path>` and the matching `vpk.1.2.161.nupkg`
to the script with `-VpkArchive <path>`. The pins in
[ffmpeg-pin.json](resources/ffmpeg-pin.json) must match the CMake cache.

The script checks both GUIs with a system-only PATH and generates SHA-256
checksums. To verify Setup, compare `(Get-FileHash .\MonoSect.Desktop-win-x64-Setup.exe).Hash`
with its entry in `SHA256SUMS.txt`. GitHub Actions also runs a silent install
on a disposable Windows runner. A signed version tag matching `version.txt`
triggers the draft release. Review [release checks](docs/PRODUCTION_READINESS.md)
before publishing. Use the [local upgrade test](docs/Windows-3.1.md#testing-an-upgrade)
to validate the same feed and binary against an isolated 3.0.0 fixture.

Hardware probes report available encoders. Jobs use stream copy or software
encoding. Some codecs and container combinations cannot be joined losslessly.

## Licence and credits

MonoSect's own source is **GPL-3.0-only** (SPDX). See [LICENSE](LICENSE) and
[third-party notices](THIRD_PARTY_NOTICES.md). Redistributors must review the
Corresponding Source requirements for the bundled FFmpeg and runtime libraries.
