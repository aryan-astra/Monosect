<div align="center">

<img src="Monosect-icon-square.png" alt="" width="84" />

# MonoSect

**Split video and audio by size or duration. Join compatible clips in playback order.**

[![Windows CI](https://github.com/aryan-astra/Monosect/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/aryan-astra/Monosect/actions/workflows/ci.yml)
[![Version 3.1.1](https://img.shields.io/badge/Windows_x64-v3.1.1-2860AC)](https://github.com/aryan-astra/Monosect/releases/tag/v3.1.1)
[![GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-545962)](LICENSE)

**[Download Setup](https://github.com/aryan-astra/Monosect/releases/download/v3.1.1/MonoSect.Desktop-win-x64-Setup.exe)** &nbsp; · &nbsp;
**[Download portable ZIP](https://github.com/aryan-astra/Monosect/releases/download/v3.1.1/Monosect-3.1.1-portable.zip)** &nbsp; · &nbsp;
[Checksums](https://github.com/aryan-astra/Monosect/releases/download/v3.1.1/SHA256SUMS.txt)

</div>

![MonoSect previews six eight-second cuts from a 48-second MP4, with a timeline and estimated sizes.](docs/screenshots/split.png)

## Get started on Windows

**Setup** installs MonoSect for your Windows account. For the **portable ZIP**,
extract the entire `MonoSect` folder to a writable location and launch
`MonoSect\MonoSect.exe`. Keep the launcher, `current`, `Update.exe` and
`.portable` together. Both editions support Windows 10 and 11 on x64.

On first launch, MonoSect checks for FFmpeg and FFprobe. It downloads missing
tools, verifies the archive and both executables against the pinned SHA-256
hashes, and stores them in `%LOCALAPPDATA%\MonoSect\tools`. Once those tools
are ready, you can work offline. Media and job history stay on your PC.

> **If setup stalls or fails**, check the connection and select **Retry**.
> If you already have the [pinned FFmpeg 9.0.2 build](https://github.com/aryan-astra/Monosect/blob/main/resources/ffmpeg-pin.json),
> choose **Locate ffmpeg.exe...** and select it in a folder that also contains
> the matching `ffprobe.exe`. MonoSect checks both files before using them.

## Split a file

1. Drop a file onto **Split** or press **Ctrl+O**. Choose a maximum size,
   a maximum duration, or both. Check the destination before starting.
2. Press **Ctrl+Enter** to preview without writing any files. Select a part
   on the timeline to see where the cut lands. **Technical** shows the
   stream details, cut decisions and log.
3. Press **F5** to split. MonoSect checks each temporary part before saving
   it. The results table shows actual sizes, durations and warnings.

The default **Keyframe-aligned copy** keeps the original quality. A cut
can move earlier to reach a keyframe. **Smart Cut** can re-encode near a
boundary for a closer cut. **Full re-encode** processes the entire file
and can change its quality. A 2 GiB limit is 2,147,483,648 bytes. An
oversized or overlong result triggers a retry or a failure.

<details>
<summary>Inspect a cut and compare the finished parts</summary>

![Technical view with a timeline selection, stream information and cut details.](docs/screenshots/technical.png)

![Verified split results with six files and the option to merge them in order.](docs/screenshots/results.png)

</details>

## Join compatible clips

Choose **Merge**, add files and use **Up** or **Down** to put them in
playback order. After a verified split, **Merge these parts** loads the
parts into an empty queue in order. Confirm the filename and destination,
then choose **Check compatibility** and **Merge files**.

![Merge queue with six MP4 parts in order and a completed compatibility check.](docs/screenshots/merge.png)

MonoSect checks the streams, timing and packet sequence. **Full decode check**
also decodes the audio and video. On a merge, it compares decoded video
frames with the inputs in order. Audio packets can cross a cut, so a duration
difference alone cannot tell you whether content went missing. Review any
warnings and check playback at the joins before deleting originals.

**F1** opens Help. **Esc** cancels a job and keeps completed parts.
**Pause** takes effect after the current part. Open **… → View** to
inspect history, logs and resource use.

## Updates and storage

Both downloads check the [latest stable GitHub release](https://github.com/aryan-astra/Monosect/releases/latest)
at launch and every six hours by default. The footer shows progress and
tells you when an update is ready. Finish your work, close the last window
and reopen MonoSect after the update finishes.

- Open **… → About and updates** to check manually, disable automatic downloads
  or choose **Close and install**. A manual check also downloads an available
  update. GitHub receives the app ID, version and a random installation ID.
- Upgrading from a portable version with manual updates? Switch to Setup or
  the new ZIP once. Keep your media outside the application folder so updates
  can safely replace it.
- The default output folder is `Videos\MonoSect`. History and shared tools
  live under `%LOCALAPPDATA%\MonoSect`. The updater uses the release's
  `.nupkg` and `releases.win-x64.json` automatically.

## What's new in 3.1.1

- First-run setup verifies the downloaded archive and both tools. Recovery
  controls let you retry or select an existing pair.
- The split timeline, ordered merge queue and technical view show cut
  decisions, verification results and update progress without leaving the app.
- MP4 joins preserve H.264 packets across interior keyframes when decoder
  settings match. Packet indexing and planning use less work on large inputs.
- The portable ZIP now uses the same in-app updater as Setup.

See the [Windows 3.1 notes](docs/Windows-3.1.md) for measured performance,
test inputs and known limits.

## Build and test

Use CMake 3.24+, Ninja, MinGW-w64 with C++23 support, the Windows SDK and
Python 3. Put FFmpeg and FFprobe on PATH before configuring to register the
[media tests](https://github.com/aryan-astra/Monosect/tree/main/tests/harness).
The Windows GUI targets x86-64-v2. The core, CLI and unit tests also build
on Linux and macOS.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMONOSECT_STRICT_WARNINGS=ON -DMONOSECT_BUILD_INSTALLER=ON
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

Use `ctest --test-dir build -N` to list configured tests. The installer option
adds the pinned Velopack 1.2.161 SDK and updater tests. The plain development
GUI uses manual updates. To test a real download from an empty directory, run
`./tools/test-first-run.ps1 -BuildDirectory build -Destination build/first-run`
with a fresh destination and an internet connection.

<details>
<summary>Build a standalone EXE for offline first launch</summary>

Configure with a folder containing the two pinned tools. The example uses
the verified files from an existing installation.

```powershell
cmake -S . -B build -G Ninja "-DMONOSECT_OFFLINE_TOOLS=$env:LOCALAPPDATA/MonoSect/tools"
cmake --build build --target MonosectOffline -j 4
ctest --test-dir build -R monosect-offline-startup --output-on-failure
```

Run `build\offline\Monosect.exe`. This local build embeds both tools and the
artwork, repairs missing or damaged tools and uses manual updates. Public
packages omit the media binaries.

</details>

<details>
<summary>Package and publish Windows releases</summary>

Use PowerShell 7.4+, the .NET 8 runtime and a fresh output directory.

```powershell
./tools/prepare-ffmpeg.ps1 -Destination ffmpeg
./tools/package-release.ps1 -BuildDirectory build -ToolsDirectory ffmpeg -Destination release -OmitMediaTools -IncludeInstaller
```

For offline packaging, pass the verified Velopack native SDK ZIP to CMake
with `-DMONOSECT_VELOPACK_ARCHIVE=<path>` and the matching NuGet package
to the script with `-VpkArchive <path>`. See the
[upgrade test](docs/Windows-3.1.md#testing-an-upgrade) and
[release checklist](docs/PRODUCTION_READINESS.md).

A push to `main` runs Windows CI. Push a signed tag matching `v` plus the
version in `version.txt` to start the
[release workflow](https://github.com/aryan-astra/Monosect/actions/workflows/release.yml).
After the build, first-run, media, portable and installer checks pass,
GitHub publishes the stable release as **Latest** automatically.

Compare `(Get-FileHash .\MonoSect.Desktop-win-x64-Setup.exe).Hash` with
the matching line in `SHA256SUMS.txt`. Git signatures cover source history.
SHA-256 hashes check download integrity. Windows code signing is separate.

</details>

## License

MonoSect is licensed under [GPL-3.0-only](LICENSE). See the
[third-party notices](THIRD_PARTY_NOTICES.md) for dependencies and the
corresponding source requirements for redistribution.
