param(
    [Parameter(Mandatory = $true)][string]$BuildDirectory,
    [Parameter(Mandatory = $true)][string]$ToolsDirectory,
    [Parameter(Mandatory = $true)][string]$Destination,
    [switch]$OmitMediaTools,
    [switch]$UseSoftwareOpenGl,
    [switch]$IncludeInstaller,
    [string]$VpkArchive
)
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$version = (Get-Content -LiteralPath (Join-Path $repo 'version.txt') -Raw).Trim()
if ($version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Invalid version.txt' }
. "$PSScriptRoot/package-smoke.ps1"

$manifest = @{
    version = $version
    sourceRevision = (& git -C $repo rev-parse HEAD).Trim()
    workingTreeDirty = [bool](& git -C $repo status --porcelain --untracked-files=no)
    compiler = (& $compiler --version | Select-Object -First 1)
    ffmpeg = $pin.MONOSECT_FFMPEG_VERSION
}

function New-ReleaseStage([string]$Stage, [string]$AppDirectory, [switch]$Installed) {
    if (Test-Path -LiteralPath $Stage) { throw "Package directory already exists: $Stage" }
    $app = Get-Item -LiteralPath (Join-Path $AppDirectory 'Monosect.exe')
    if ($app.VersionInfo.ProductVersion -ne $version) {
        throw "Expected MonoSect $version, found $($app.VersionInfo.ProductVersion). Rebuild before packaging."
    }
    New-Item -ItemType Directory -Path $Stage | Out-Null
    Copy-Item -LiteralPath $app.FullName, $pinPath -Destination $Stage
    if ($Installed) {
        Copy-Item -LiteralPath (Join-Path $AppDirectory 'velopack_libc.dll') -Destination $Stage
    }
    Copy-ImportedLibraries (Join-Path $Stage 'Monosect.exe')
    foreach ($file in 'LICENSE', 'README.md', 'THIRD_PARTY_NOTICES.md', 'Monosect-icon-square.png', 'Monosect-full-logo.png') {
        Copy-Item -LiteralPath (Join-Path $repo $file) -Destination $Stage
    }
    Copy-Item -LiteralPath (Join-Path $repo 'docs/licenses') -Destination $Stage -Recurse
    $docs = New-Item -ItemType Directory -Path (Join-Path $Stage 'docs')
    foreach ($document in 'PRODUCTION_READINESS.md', 'Windows-3.1.md') {
        Copy-Item -LiteralPath (Join-Path $repo "docs/$document") -Destination $docs.FullName
    }
    Copy-Item -LiteralPath (Join-Path $repo 'docs/audits') -Destination $docs.FullName -Recurse
    $screenshots = New-Item -ItemType Directory -Path (Join-Path $docs.FullName 'screenshots')
    foreach ($image in 'split.png', 'technical.png', 'results.png', 'merge.png') {
        Copy-Item -LiteralPath (Join-Path $repo "docs/screenshots/$image") -Destination $screenshots.FullName
    }
    $manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Stage 'build-manifest.json') -Encoding utf8

    $bundle = !$Installed -and !$OmitMediaTools
    if ($bundle) {
        foreach ($notice in 'FFmpeg-LICENSE.txt', 'FFmpeg-README.txt') {
            Copy-Item -LiteralPath (Join-Path $ToolsDirectory $notice) -Destination $Stage
        }
    } else {
        $firstRun = 'FFmpeg and ffprobe are downloaded from the pinned upstream build on first launch. Internet access is required.'
        if ($Installed) {
            $firstRun += ' For a portable copy, extract the entire MonoSect folder to a writable location. Run MonoSect.exe in that folder and keep your media outside it.'
        } else {
            $firstRun += ' The portable folder must be writable.'
        }
        $firstRun | Set-Content -LiteralPath (Join-Path $Stage 'FIRST-RUN.txt') -Encoding utf8
    }
    Invoke-PackageSmokeTest -Stage $Stage -BundleMediaTools:$bundle
}

$output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
if ($IncludeInstaller) {
    $installedDirectory = Join-Path $BuildDirectory 'installed'
    foreach ($name in 'Monosect.exe', 'velopack_libc.dll') {
        if (!(Test-Path -LiteralPath (Join-Path $installedDirectory $name) -PathType Leaf)) {
            throw "Missing $name in $installedDirectory. Build the installed target before packaging."
        }
    }
    # Both public editions use the same update-capable payload, without bundled media tools.
    $installedStage = Join-Path $output "Monosect-$version-installed"
    New-ReleaseStage -Stage $installedStage -AppDirectory $installedDirectory -Installed
    $assets = & "$PSScriptRoot/package-installer.ps1" -StagePath $installedStage -Destination $output -VpkArchive $VpkArchive
    & "$PSScriptRoot/test-portable.ps1" -BuildDirectory $BuildDirectory -ToolsDirectory $ToolsDirectory `
        -ReleaseDirectory $output -UseSoftwareOpenGl:$UseSoftwareOpenGl
} else {
    # Local builds can still ship the plain executable with optional offline tools.
    $portableStage = Join-Path $output "Monosect-$version"
    $zipName = "Monosect-$version-portable.zip"
    New-ReleaseStage -Stage $portableStage -AppDirectory $BuildDirectory
    Compress-Archive -Path (Join-Path $portableStage '*') -DestinationPath (Join-Path $output $zipName) -Force
    $assets = @($zipName)
}
$checksums = foreach ($name in $assets) {
    $hash = (Get-FileHash -LiteralPath (Join-Path $output $name) -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $name"
}
$checksums | Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt') -Encoding ascii
