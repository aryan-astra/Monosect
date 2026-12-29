# MonoSect 3.1 for Windows

MonoSect splits a file under a size or duration limit and joins compatible media.
Use **Ctrl+O** to choose files, **Ctrl+Enter** to preview and **F5** to run.
The preview writes no media. **Esc** cancels a job and retains completed files.
The **…** menu opens Help, history, logs, resources and update controls.

## Design choices

The local BitFly desktop app informed the two-mode switch, quiet controls,
short transitions and the choice to keep advanced settings out of the main path.
MonoSect uses its existing C++ interface. It requires no browser or new UI runtime.

| Decision | What changes for the user | Reference |
| --- | --- | --- |
| One primary action per stage | Choose a file, check the plan, then save. The Merge action waits for compatibility checks. | [Fluent button guidance](https://fluent2.microsoft.design/components/web/react/core/button/usage) |
| Adapt to available space | Narrow windows stack panels. The part table keeps the most useful columns. Select a timeline segment to inspect the cut. | [Windows responsive layouts](https://learn.microsoft.com/en-us/windows/apps/design/layout/responsive-design) |
| Respect motion settings | The mode indicator moves between tasks. Content fades without changing the location of the controls. Windows can turn animations off. | [Windows motion](https://learn.microsoft.com/en-us/windows/apps/design/signature-experiences/motion) |
| Keep status near the work | The footer shows update progress without taking focus. Unknown totals use a busy indicator. Completed parts and warnings remain visible. | [Progress controls](https://learn.microsoft.com/en-us/windows/apps/develop/ui/controls/progress-controls) and [InfoBar](https://learn.microsoft.com/en-us/windows/apps/develop/ui/controls/infobar) |
| Protect active work | Keyboard actions respect open menus and text fields. Closing during a job offers to keep it running. | [Windows keyboard interactions](https://learn.microsoft.com/en-us/windows/apps/develop/input/keyboard-interactions) and [WCAG2ICT](https://www.w3.org/TR/wcag2ict-22/) |

Native test renders covered wide, narrow and scaled windows. The interface
uses Dear ImGui. Keyboard navigation and visual checks do not establish full
screen reader support. Test with Narrator and Windows UI Automation before
making an accessibility conformance claim.

## Media processing

- Packet indexing reads common compact FFprobe rows directly and falls back
  to the general parser when needed. Ordered audio avoids a redundant sort.
  Planning walks ordered candidates without allocating a second large grid.
- Single-track trims can write directly. The combined MP4 path is restricted
  to eligible aligned H.264 and AAC tracks. It checks packet timing and flags,
  then falls back to separate trims if the candidate cannot be validated.
  Video with reordered frames and other layouts can use a different path.
- The split verifier streams the output summary. File size, duration, streams
  and keyframes are checked before a file is committed. An invalid duration
  cannot pass as zero. A duration difference alone does not prove duplication.
- Merge checks compatible stream properties, timing and packet sequences.
  For H.264 parts from the same MP4 or Matroska family, MonoSect compares
  decoder settings before joining. When the settings match, the merge keeps
  each packet intact, including keyframes in the middle of a part.
  Matroska uses demuxed packet hashes because a file offset can refer to a
  container block. Other paths report warnings when payload bytes cannot be
  checked. Full decode adds a slower decoded video comparison. Decoded audio
  samples across lossy joins are not guaranteed to be identical.

The design follows FFmpeg’s [concat demuxer requirements](https://ffmpeg.org/ffmpeg-formats.html#concat),
[packet inspection and hashing options](https://ffmpeg.org/ffprobe.html#Main-options)
and [stream copy behavior](https://ffmpeg.org/ffmpeg.html#Streamcopy).
A media file can be rejected if its tracks or timing cannot be verified.
Keep originals until you have checked playback at the joins.

## Measurements

These are local Windows x64 measurements with pinned FFmpeg 9.0.2.
The baseline is revision `0bf6977`, which already contains the startup
repair. Both builds used the same compiler and Release configuration.
Runs alternated the order of the builds and used a fresh process per sample.
Numbers below are medians. They describe these test inputs on one computer.

### In-memory packet indexing and planning

The test times ingest, index finalization and planning together. It excludes
file I/O, FFmpeg and rendering. Five paired runs per row produced matching
plan digests. Peak working set includes the process and the input data.

| Synthetic case | Packets | Parts | Time before → after | Peak working set before → after |
| --- | ---: | ---: | ---: | ---: |
| Ordered audio | 300,000 | 7 | 1,237 → 291 ms | 54.54 → 53.20 MiB |
| Reordered video | 300,000 | 38 | 1,959 → 454 ms | 39.18 → 38.36 MiB |
| Smart Cut plan | 300,000 | 140 | 1,268 → 242 ms | 41.85 → 38.37 MiB |
| Many parts | 500,000 | 696 | 1,480 → 285 ms | 66.39 → 66.19 MiB |

### Complete CLI splits

Fifteen pairs per fixture included probing, writing, verification and history.
The test used a new directory and history file for each run. The Windows job
includes the CLI and its children. CPU is total kernel plus user time, so it
can exceed elapsed time. Transfers include writes to pipes and files.
Peak job memory is a different metric from the working set above.
See Microsoft’s [job accounting](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_accounting_information),
[I/O counters](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-io_counters)
and [job memory](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_extended_limit_information).

| Input and limit | Parts | Elapsed ms | CPU ms | Write transfers in bytes | Peak job MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Audio only, 2 s | 6 | 1,578 → 1,437 | 1,891 → 1,625 | 397,567 → 267,510 | 21.86 → 21.47 |
| Short GOP video, 2 s | 3 | 984 → 796 | 1,156 → 938 | 1,463,283 → 759,746 | 22.13 → 21.80 |
| Aligned H.264 and AAC, 3 s | 5 | 1,844 → 1,078 | 2,172 → 1,313 | 2,344,070 → 1,279,120 | 23.08 → 22.57 |

The new build finished faster in 12 of 15 audio pairs and all 30 video
pairs. One five-pair batch had slower median audio time. Background load,
caching and process startup matter on these short clips. The output media
sizes changed by at most 176 bytes per job. The substantial savings are in
intermediate writes. Benchmark large recordings separately before making
capacity estimates.

### Reproducing the measurements

Use the same Release compiler for both revisions. Compile the two harnesses
below from the 3.1 tree. For the baseline index benchmark, use that revision’s
own headers and static library. Compare digests before comparing times.

```powershell
g++ -std=c++23 -O3 -Isrc -Itests tests/harness/media_bench.cpp build/libmonosect_core.a -lbcrypt -lshell32 -lole32 -o build/plan-bench.exe
g++ -std=c++23 -O2 -municode tests/harness/split_bench.cpp -o build/split-bench.exe
foreach ($case in 'ordered_audio','reordered_video','smart_cut','long_many_parts') {
    & ./build/plan-bench.exe $case
}
$sample = (New-Item -ItemType Directory -Path "build/sample-$([guid]::NewGuid())").FullName
& ./build/split-bench.exe build/monosect-cli.exe build/e2e/fixtures/h264_cfr.mp4 3 $sample "$env:LOCALAPPDATA/MonoSect/tools"
```

Run the media suite first to generate the fixtures. The other two inputs are
`audio_only.m4a` and `h264_shortgop.mp4`. Only the test harness has a
two-minute timeout. Its JSON fields are milliseconds for wall and CPU time,
bytes for read, write and commit, and a process count.

## Windows releases and updates

Setup and the extracted portable ZIP include the same Velopack 1.2.161
runtime. Run the portable launcher in the root of the extracted folder.
Keep the launcher, updater, `.portable` file and `current` directory together.
The local single-file build embeds the verified media tools for offline
recovery and is updated manually.

1. Push the signed source revision to `main` and run the checks. When ready
   to publish, push a signed tag matching `v` plus the value of `version.txt`.
   The application ID is `MonoSect.Desktop` and the channel is `win-x64`.
2. Verify Setup, the portable ZIP, `releases.win-x64.json`,
   `MonoSect.Desktop-<version>-win-x64-full.nupkg` and `SHA256SUMS.txt`.
   The feed must describe the single full package by ID, stable version,
   filename, length and SHA-256. Public packages omit the media binaries.
3. After the checks pass, the tag workflow publishes all assets in a stable
   GitHub release marked **Latest**. There is no manual publishing step.
   Confirm the public `releases/latest/download/` links work through GitHub
   redirects. A regular branch push cannot publish a release.
4. On startup and every six hours, the background worker checks the feed.
   Failed automatic checks back off from 15 minutes to six hours. A new
   stable version downloads inside the app. A missing network connection
   leaves local editing available once the media tools are present.
5. The footer shows progress or a ready notification. **… → About and updates**
   offers a manual check, an automatic download preference and **Close and
   install**. The last window must have exclusive access to apply the update.
   Reopen the app normally. The installer does not force a restart.

The update client trusts GitHub and the release publisher. It checks the
package against its feed and checks the updater again before handoff. Those
checks cannot authenticate a publisher if both files are replaced together.
For public releases, protect release permissions and review the Windows
code-signing configuration separately from source and checksum signing.

See [GitHub release links](https://docs.github.com/en/repositories/releasing-projects-on-github/linking-to-releases),
[Velopack packaging](https://docs.velopack.io/packaging/overview),
[Windows packages](https://docs.velopack.io/packaging/operating-systems/windows),
[code signing](https://docs.velopack.io/packaging/signing),
the [pinned HTTP source](https://github.com/velopack/velopack/blob/1.2.161/src/lib-rust/src/sources/http.rs#L33-L52)
and [startup hooks](https://github.com/velopack/velopack/blob/1.2.161/src/lib-rust/src/app.rs#L117-L175).

### Testing an upgrade

Use a clean build with the installer target enabled. Point `-PreviousDirectory`
at a directory containing the original 3.0.0 full package. The test verifies
its pinned checksum, stages a disposable portable installation, uses the
background update session against a local feed and waits for Velopack to
apply the package. It checks the payload against the new archive and verifies
two files outside the replaced application directory.

```powershell
cmake --build build --target monosect-apply-fixture
./tools/test-upgrade.ps1 -BuildDirectory build -ReleaseDirectory release -PreviousDirectory "path/to/previous-package-folder"
```

The test uses the actual updater and hooks. It cannot establish live GitHub
asset availability or the behavior of a new Setup installation. Check the
hosted Windows installer job and validate the published feed on a separate
test installation before announcing an update.
