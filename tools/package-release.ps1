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
$pinPath = Join-Path $repo 'resources/ffmpeg-pin.json'
$pin = Get-Content -LiteralPath $pinPath -Raw | ConvertFrom-Json
$cache = Get-Content -LiteralPath (Join-Path $BuildDirectory 'CMakeCache.txt')
foreach ($entry in $pin.PSObject.Properties) {
    if ($entry.Name -like 'MONOSECT_*' -and $cache -cnotcontains "$($entry.Name):STRING=$($entry.Value)") {
        throw "Build uses a different $($entry.Name). Reconfigure with the repository pins and rebuild."
    }
}
# Package every non-system DLL imported by the executable and its runtime libraries.
$compilerEntry = $cache | Select-String -Pattern '^CMAKE_CXX_COMPILER:(?:FILEPATH|STRING)=(.+)$'
if (-not $compilerEntry) { throw 'The build does not identify its C++ compiler' }
$compiler = $compilerEntry.Matches[0].Groups[1].Value
$compilerDirectory = Split-Path $compiler
function Copy-ImportedLibraries([string]$RootBinary) {
    $stage = Split-Path $RootBinary -Parent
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
            # The installed target supplies its own Velopack runtime.
            $target = Join-Path $stage $dll
            if (!(Test-Path -LiteralPath $target)) {
                $runtime = Join-Path $compilerDirectory $dll
                if (!(Test-Path -LiteralPath $runtime)) { throw "A required DLL is missing: $dll" }
                Copy-Item -LiteralPath $runtime -Destination $target
            }
            $pending.Enqueue($target)
        }
    }
}

$manifest = @{
    version = $version
    sourceRevision = (& git -C $repo rev-parse HEAD).Trim()
    workingTreeDirty = [bool](& git -C $repo status --porcelain --untracked-files=no)
    compiler = (& $compiler --version | Select-Object -First 1)
    ffmpeg = $pin.MONOSECT_FFMPEG_VERSION
}

function Invoke-PackageSmokeTest([string]$Stage, [switch]$BundleMediaTools) {
    $previousPath = $env:PATH
    $previousGallium = $env:GALLIUM_DRIVER
    $temporaryTools = @()
    $packageLibraries = @(Get-ChildItem -LiteralPath $Stage -Filter '*.dll' | Select-Object -ExpandProperty Name)
    try {
        # Hosted Windows runners may have no OpenGL 3.3 driver. Mesa is test-only.
        if ($UseSoftwareOpenGl) {
            foreach ($driver in 'opengl32.dll', 'libgallium_wgl.dll') {
                $driverTarget = Join-Path $Stage $driver
                Copy-Item -LiteralPath (Join-Path $compilerDirectory $driver) -Destination $driverTarget
                Copy-ImportedLibraries $driverTarget
            }
            $env:GALLIUM_DRIVER = 'llvmpipe'
        }
        foreach ($tool in 'ffmpeg', 'ffprobe') {
            $binary = (Get-Item -LiteralPath (Join-Path $ToolsDirectory "$tool.exe")).FullName
            $key = if ($tool -eq 'ffmpeg') { 'MONOSECT_FFMPEG_EXE_SHA256' } else { 'MONOSECT_FFPROBE_EXE_SHA256' }
            if ((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash -ne $pin.$key) {
                throw "$tool executable digest mismatch"
            }
            $target = Join-Path $Stage "$tool.exe"
            if (!$BundleMediaTools) {
                # The smoke test only reads these tools. Avoid two 200 MiB copies on the same volume.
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

        $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
        $smokeOutput = Join-Path $Stage 'smoke-stdout.log'
        $smokeError = Join-Path $Stage 'smoke-stderr.log'
        $process = Start-Process -FilePath (Join-Path $Stage 'Monosect.exe') -ArgumentList '--smoke-test' `
            -WorkingDirectory $Stage -WindowStyle Hidden -PassThru -RedirectStandardOutput $smokeOutput -RedirectStandardError $smokeError
        try {
            if (!$process.WaitForExit(30000)) {
                $process.Kill($true)
                $process.WaitForExit()
                throw "GUI smoke test timed out in $Stage"
            }
            if ($process.ExitCode -ne 0) {
                $diagnostic = Get-Content -LiteralPath $smokeError -Raw
                throw "GUI smoke test failed in $Stage ($($process.ExitCode)). $diagnostic"
            }
        } finally { $process.Dispose() }
        Remove-Item -LiteralPath $smokeOutput, $smokeError
    } finally {
        $env:PATH = $previousPath
        $env:GALLIUM_DRIVER = $previousGallium
        if ($UseSoftwareOpenGl) {
            $drivers = Get-ChildItem -LiteralPath $Stage -Filter '*.dll' | Where-Object Name -NotIn $packageLibraries
            foreach ($driver in $drivers) { Remove-Item -LiteralPath $driver.FullName }
        }
        foreach ($file in $temporaryTools) {
            if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
        }
    }
    Write-Host "GUI smoke test passed with only Windows system directories on PATH: $Stage"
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
    Copy-Item -LiteralPath (Join-Path $repo 'docs/PRODUCTION_READINESS.md') -Destination $docs.FullName
    Copy-Item -LiteralPath (Join-Path $repo 'docs/audits') -Destination $docs.FullName -Recurse
    $manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Stage 'build-manifest.json') -Encoding utf8

    $bundle = !$Installed -and !$OmitMediaTools
    if ($bundle) {
        foreach ($notice in 'FFmpeg-LICENSE.txt', 'FFmpeg-README.txt') {
            Copy-Item -LiteralPath (Join-Path $ToolsDirectory $notice) -Destination $Stage
        }
    } else {
        $firstRun = 'FFmpeg and ffprobe are downloaded from the pinned upstream build on first launch. Internet access is required.'
        if (!$Installed) { $firstRun += ' The portable folder must be writable.' }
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
}
$portableStage = Join-Path $output "Monosect-$version"
$zipName = "Monosect-$version-portable.zip"
New-ReleaseStage -Stage $portableStage -AppDirectory $BuildDirectory
Compress-Archive -Path (Join-Path $portableStage '*') -DestinationPath (Join-Path $output $zipName) -Force
$assets = @($zipName)
if ($IncludeInstaller) {
    $installedStage = Join-Path $output "Monosect-$version-installed"
    New-ReleaseStage -Stage $installedStage -AppDirectory $installedDirectory -Installed
    $assets += & "$PSScriptRoot/package-installer.ps1" -StagePath $installedStage -Destination $output -VpkArchive $VpkArchive
}
$checksums = foreach ($name in $assets) {
    $hash = (Get-FileHash -LiteralPath (Join-Path $output $name) -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $name"
}
$checksums | Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt') -Encoding ascii
