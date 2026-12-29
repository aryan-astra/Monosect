# Exercise the portable GUI's actual download, verification, extraction and startup.
# The resulting tools are used by the media suite, avoiding a second download.
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$Destination,
    [switch]$UseSoftwareOpenGl
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/package-smoke.ps1"
$stage = (New-Item -ItemType Directory -Path $Destination).FullName
foreach ($name in 'Monosect.exe', 'Monosect-icon-square.png', 'Monosect-full-logo.png') {
    Copy-Item -LiteralPath (Join-Path $BuildDirectory $name) -Destination $stage
}
Copy-ImportedLibraries (Join-Path $stage 'Monosect.exe')
Invoke-PackageSmokeTest -Stage $stage -FirstRun
foreach ($tool in 'ffmpeg', 'ffprobe') {
    $file = Join-Path $stage "$tool.exe"
    $key = "MONOSECT_$($tool.ToUpperInvariant())"
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $pin."${key}_EXE_SHA256") {
        throw "First-run $tool digest mismatch"
    }
    if ($env:GITHUB_ENV) { "$key=$file" | Out-File -FilePath $env:GITHUB_ENV -Append -Encoding utf8 }
}
if (Get-ChildItem -LiteralPath $stage -Force -Filter '.ffmpeg-*') { throw 'FFmpeg staging files were left behind.' }
