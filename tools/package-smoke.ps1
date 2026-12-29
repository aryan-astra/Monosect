# Dot-source with BuildDirectory, ToolsDirectory and UseSoftwareOpenGl from the
# release or installation test. Both variants must match the compiled pins.
$pinPath = Join-Path $PSScriptRoot '../resources/ffmpeg-pin.json'
$pin = Get-Content -LiteralPath $pinPath -Raw | ConvertFrom-Json
$cache = Get-Content -LiteralPath (Join-Path $BuildDirectory 'CMakeCache.txt')
foreach ($entry in $pin.PSObject.Properties) {
    if ($entry.Name -like 'MONOSECT_*' -and $cache -cnotcontains "$($entry.Name):STRING=$($entry.Value)") {
        throw "Build uses a different $($entry.Name). Reconfigure with the repository pins and rebuild."
    }
}

$compilerEntry = $cache | Select-String -Pattern '^CMAKE_CXX_COMPILER:(?:FILEPATH|STRING)=(.+)$'
if (-not $compilerEntry) { throw 'The build does not identify its C++ compiler' }
$compiler = $compilerEntry.Matches[0].Groups[1].Value
$compilerDirectory = Split-Path $compiler

# Keep the real application imports. Record only new test dependencies for cleanup.
function Copy-ImportedLibraries([string]$RootBinary, [Collections.Generic.List[string]]$TemporaryFiles) {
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
                [IO.File]::Copy($runtime, $target)
                if ($null -ne $TemporaryFiles) { $TemporaryFiles.Add($target) }
            }
            $pending.Enqueue($target)
        }
    }
}

function Invoke-PackageSmokeTest([string]$Stage, [switch]$BundleMediaTools, [switch]$FirstRun) {
    $Stage = (Resolve-Path -LiteralPath $Stage).Path
    $smokeOutput = Join-Path $Stage 'smoke-stdout.log'
    $smokeError = Join-Path $Stage 'smoke-stderr.log'
    foreach ($path in $smokeOutput, $smokeError, (Join-Path $Stage 'ffmpeg.exe'), (Join-Path $Stage 'ffprobe.exe')) {
        if (Test-Path -LiteralPath $path) { throw "Smoke test would overwrite $path" }
    }
    $previousPath = $env:PATH
    $previousGallium = $env:GALLIUM_DRIVER
    $temporaryFiles = [Collections.Generic.List[string]]::new()
    try {
        # Hosted Windows runners may have no OpenGL 3.3 driver. Mesa is test-only.
        if ($UseSoftwareOpenGl) {
            $drivers = 'opengl32.dll', 'libgallium_wgl.dll'
            foreach ($driver in $drivers) {
                $driverTarget = Join-Path $Stage $driver
                [IO.File]::Copy((Join-Path $compilerDirectory $driver), $driverTarget)
                $temporaryFiles.Add($driverTarget)
            }
            foreach ($driver in $drivers) {
                Copy-ImportedLibraries -RootBinary (Join-Path $Stage $driver) -TemporaryFiles $temporaryFiles
            }
            $env:GALLIUM_DRIVER = 'llvmpipe'
        }
        # First-run testing must start without temporary copies of the media tools.
        $toolsToStage = if (!$FirstRun) { 'ffmpeg', 'ffprobe' }
        foreach ($tool in $toolsToStage) {
            $binary = (Get-Item -LiteralPath (Join-Path $ToolsDirectory "$tool.exe")).FullName
            $key = if ($tool -eq 'ffmpeg') { 'MONOSECT_FFMPEG_EXE_SHA256' } else { 'MONOSECT_FFPROBE_EXE_SHA256' }
            if ((Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash -ne $pin.$key) {
                throw "$tool executable digest mismatch"
            }
            $target = Join-Path $Stage "$tool.exe"
            if (!$BundleMediaTools) {
                # The smoke test only reads these tools. Avoid two 200 MiB copies on the same volume.
                try {
                    New-Item -ItemType HardLink -Path $target -Target $binary -ErrorAction Stop | Out-Null
                    $temporaryFiles.Add($target)
                    continue
                } catch {
                    Write-Verbose "Hard link unavailable for $tool, using a temporary copy."
                }
            }
            [IO.File]::Copy($binary, $target)
            if (!$BundleMediaTools) { $temporaryFiles.Add($target) }
        }

        $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
        $mode = if ($FirstRun) { '--smoke-test-setup' } else { '--smoke-test' }
        $timeout = if ($FirstRun) { [TimeSpan]::FromMinutes(16) } else { [TimeSpan]::FromSeconds(30) }
        $process = Start-Process -FilePath (Join-Path $Stage 'Monosect.exe') -ArgumentList $mode `
            -WorkingDirectory $Stage -WindowStyle Hidden -PassThru -RedirectStandardOutput $smokeOutput -RedirectStandardError $smokeError
        try {
            if (!$process.WaitForExit($timeout)) {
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
        foreach ($file in $temporaryFiles) {
            if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
        }
    }
    Write-Host "GUI smoke test passed with only Windows system directories on PATH: $Stage"
}
