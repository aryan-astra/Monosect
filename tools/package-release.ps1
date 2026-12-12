param(
    [Parameter(Mandatory = $true)][string]$BuildDirectory,
    [Parameter(Mandatory = $true)][string]$ToolsDirectory,
    [Parameter(Mandatory = $true)][string]$Destination,
    [switch]$OmitMediaTools,
    [switch]$UseSoftwareOpenGl
)
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$version = (Get-Content -LiteralPath (Join-Path $repo 'version.txt') -Raw).Trim()
if ($version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Invalid version.txt' }
$app = Get-Item -LiteralPath (Join-Path $BuildDirectory 'Monosect.exe')
if ($app.VersionInfo.ProductVersion -ne $version) {
    throw "Expected MonoSect $version, found $($app.VersionInfo.ProductVersion). Rebuild before packaging."
}
$pinPath = Join-Path $repo 'resources/ffmpeg-pin.json'
$pin = Get-Content -LiteralPath $pinPath -Raw | ConvertFrom-Json
$cache = Get-Content -LiteralPath (Join-Path $BuildDirectory 'CMakeCache.txt')
foreach ($entry in $pin.PSObject.Properties) {
    if ($entry.Name -like 'MONOSECT_*' -and $cache -cnotcontains "$($entry.Name):STRING=$($entry.Value)") {
        throw "Build uses a different $($entry.Name). Reconfigure with the repository pins and rebuild."
    }
}
$output = [IO.Path]::GetFullPath($Destination)
$stage = Join-Path $output "Monosect-$version"
if (Test-Path -LiteralPath $stage) { throw "Package directory already exists: $stage" }
New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item -LiteralPath $app.FullName, $pinPath -Destination $stage
if (-not $OmitMediaTools) {
    foreach ($notice in @('FFmpeg-LICENSE.txt', 'FFmpeg-README.txt')) {
        Copy-Item -LiteralPath (Join-Path $ToolsDirectory $notice) -Destination $stage
    }
}
foreach ($file in @('LICENSE', 'THIRD_PARTY_NOTICES.md')) {
    Copy-Item -LiteralPath (Join-Path $repo $file) -Destination $stage
}
# The repository banner is not a runtime asset.
Get-Content -LiteralPath (Join-Path $repo 'README.md') -Encoding utf8 |
    Where-Object { $_ -notmatch '^\s*<img src="Monosect-full-logo\.png"' } |
    Set-Content -LiteralPath (Join-Path $stage 'README.md') -Encoding utf8
Copy-Item -LiteralPath (Join-Path $repo 'docs/licenses') -Destination $stage -Recurse
New-Item -ItemType Directory -Path (Join-Path $stage 'docs') | Out-Null
Copy-Item -LiteralPath (Join-Path $repo 'docs/PRODUCTION_READINESS.md') -Destination (Join-Path $stage 'docs')
Copy-Item -LiteralPath (Join-Path $repo 'docs/audits') -Destination (Join-Path $stage 'docs') -Recurse

# Package every non-system DLL imported by the executable and its runtime libraries.
$compilerEntry = $cache | Select-String -Pattern '^CMAKE_CXX_COMPILER:(?:FILEPATH|STRING)=(.+)$'
if (-not $compilerEntry) { throw 'The build does not identify its C++ compiler' }
$compiler = $compilerEntry.Matches[0].Groups[1].Value
$compilerDirectory = Split-Path $compiler
function Copy-ImportedLibraries([string]$RootBinary) {
    $pending = [Collections.Generic.Queue[string]]::new()
    $pending.Enqueue($RootBinary)
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    while ($pending.Count) {
        $binary = $pending.Dequeue()
        $imports = & (Join-Path $compilerDirectory 'objdump.exe') -p $binary
        if ($LASTEXITCODE -ne 0) { throw "Could not inspect imports: $binary" }
        foreach ($line in $imports) {
            if ($line -notmatch 'DLL Name:\s*(\S+)') { continue }
            $dll = $Matches[1]
            if (-not $seen.Add($dll)) { continue }
            if ($dll -match '^(api-ms-win-|ext-ms-win-)' -or
                (Test-Path -LiteralPath (Join-Path "$env:SystemRoot/System32" $dll))) { continue }
            $runtime = Join-Path $compilerDirectory $dll
            if (-not (Test-Path -LiteralPath $runtime)) { throw "A required DLL is missing: $dll" }
            $target = Join-Path $stage $dll
            Copy-Item -LiteralPath $runtime -Destination $target
            $pending.Enqueue($target)
        }
    }
}
Copy-ImportedLibraries (Join-Path $stage 'Monosect.exe')
# Hosted Windows runners may have no OpenGL 3.3 driver. Mesa is test-only.
$softwareLibraries = @()
if ($UseSoftwareOpenGl) {
    $packageLibraries = @(Get-ChildItem -LiteralPath $stage -Filter '*.dll' | Select-Object -ExpandProperty Name)
    foreach ($driver in @('opengl32.dll', 'libgallium_wgl.dll')) {
        $driverTarget = Join-Path $stage $driver
        Copy-Item -LiteralPath (Join-Path $compilerDirectory $driver) -Destination $driverTarget
        Copy-ImportedLibraries $driverTarget
    }
    $softwareLibraries = @(Get-ChildItem -LiteralPath $stage -Filter '*.dll' |
        Where-Object Name -NotIn $packageLibraries | Select-Object -ExpandProperty FullName)
}
$manifest = @{
    version = $version
    sourceRevision = (& git -C $repo rev-parse HEAD).Trim()
    workingTreeDirty = [bool](& git -C $repo status --porcelain --untracked-files=no)
    compiler = (& $compiler --version | Select-Object -First 1)
    ffmpeg = $pin.MONOSECT_FFMPEG_VERSION
}
$manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $stage 'build-manifest.json') -Encoding utf8

$previousPath = $env:PATH
$previousGallium = $env:GALLIUM_DRIVER
$temporaryTools = @()
try {
    foreach ($tool in @('ffmpeg', 'ffprobe')) {
        $binary = (Get-Item -LiteralPath (Join-Path $ToolsDirectory "$tool.exe")).FullName
        $key = if ($tool -eq 'ffmpeg') { 'MONOSECT_FFMPEG_EXE_SHA256' } else { 'MONOSECT_FFPROBE_EXE_SHA256' }
        if ((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash -ne $pin.$key) {
            throw "$tool executable digest mismatch"
        }
        $target = Join-Path $stage "$tool.exe"
        if ($OmitMediaTools) {
            # The smoke test only reads the tools. Avoid copying 200 MiB just to
            # remove it again on the same volume. Bundled releases always copy.
            $temporaryTools += $target
            try {
                New-Item -ItemType HardLink -Path $target -Target $binary -ErrorAction Stop | Out-Null
                continue
            } catch {
                Write-Verbose "Hard link unavailable for $tool, using a temporary copy."
            }
        }
        Copy-Item -LiteralPath $binary -Destination $target
    }
    if ($UseSoftwareOpenGl) { $env:GALLIUM_DRIVER = 'llvmpipe' }
    $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
    $smokeOutput = Join-Path $stage 'smoke-stdout.log'
    $smokeError = Join-Path $stage 'smoke-stderr.log'
    $process = Start-Process -FilePath (Join-Path $stage 'Monosect.exe') -ArgumentList '--smoke-test' -WorkingDirectory $stage -WindowStyle Hidden -PassThru -RedirectStandardOutput $smokeOutput -RedirectStandardError $smokeError
    if (-not $process.WaitForExit(30000)) {
        $process.Kill($true)
        throw 'Packaged GUI smoke test timed out'
    }
    if ($process.ExitCode -ne 0) {
        $diagnostic = Get-Content -LiteralPath $smokeError -Raw
        throw "Packaged GUI smoke test failed: $($process.ExitCode). $diagnostic"
    }
    $process.Dispose()
    Remove-Item -LiteralPath $smokeOutput, $smokeError
} finally {
    $env:PATH = $previousPath
    $env:GALLIUM_DRIVER = $previousGallium
    foreach ($file in ($temporaryTools + $softwareLibraries)) {
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
}
if ($OmitMediaTools) {
    'FFmpeg and ffprobe are downloaded from the pinned upstream build on first launch. Internet access and write permission to this folder are required for that setup.' |
        Set-Content -LiteralPath (Join-Path $stage 'FIRST-RUN.txt') -Encoding utf8
}
$zip = Join-Path $output "Monosect-$version-portable.zip"
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -Force
$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
"$hash  $([IO.Path]::GetFileName($zip))" | Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt') -Encoding ascii
Write-Host "Package passed the GUI smoke test with only Windows system directories on PATH: $zip"
