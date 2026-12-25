#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ToolsDirectory,
    [string]$BuildDirectory = 'build',
    [string]$ReleaseDirectory = 'release',
    [switch]$UseSoftwareOpenGl
)

$ErrorActionPreference = 'Stop'
# Setup creates per-user shortcuts and an uninstall entry. Only a disposable VM may run it.
if (!$IsWindows -or $env:GITHUB_ACTIONS -cne 'true' -or $env:RUNNER_ENVIRONMENT -cne 'github-hosted' -or
    $env:RUNNER_OS -cne 'Windows' -or !$env:RUNNER_TEMP) {
    throw 'The installer smoke test requires a GitHub-hosted Windows runner.'
}

$repo = Split-Path $PSScriptRoot -Parent
. "$PSScriptRoot/package-smoke.ps1"
$version = (Get-Content -LiteralPath (Join-Path $repo 'version.txt') -Raw).Trim()
$id = 'MonoSect.Desktop'
$channel = 'win-x64'
$setup = Get-Item -LiteralPath (Join-Path $ReleaseDirectory "$id-$channel-Setup.exe")
$package = Get-Item -LiteralPath (Join-Path $ReleaseDirectory "$id-$version-$channel-full.nupkg")
$root = Join-Path $env:RUNNER_TEMP ('MonoSect-' + [guid]::NewGuid().ToString('N'))
$current = Join-Path $root 'current'
$log = "$root.log"

# Silent setup runs the install hook but skips launching the interactive application.
$arguments = '--silent --installto "{0}" --log "{1}"' -f $root, $log
$process = Start-Process -FilePath $setup.FullName -ArgumentList $arguments -WindowStyle Hidden -PassThru
try {
    if (!$process.WaitForExit(90000)) {
        $process.Kill($true)
        $process.WaitForExit()
        throw 'MonoSect setup timed out.'
    }
    # Velopack 1.2.161 treats install hook failure as a warning, even on a zero exit code.
    if ($process.ExitCode -ne 0 -or !(Select-String -LiteralPath $log -SimpleMatch 'Hook executed successfully' -Quiet)) {
        Get-Content -LiteralPath $log -Tail 30 -ErrorAction SilentlyContinue | Out-Host
        throw "MonoSect setup or its install hook failed (setup exit code $($process.ExitCode))."
    }
} finally { $process.Dispose() }
if (Get-Process -Name Monosect -ErrorAction SilentlyContinue) { throw 'Silent setup left MonoSect running.' }

$cached = @(Get-ChildItem -LiteralPath (Join-Path $root 'packages') -File -Filter '*.nupkg')
if ($cached.Count -ne 1 -or (Get-FileHash -LiteralPath $cached[0].FullName).Hash -ne
    (Get-FileHash -LiteralPath $package.FullName).Hash) {
    throw 'The installer payload differs from the published full package.'
}
$metadata = ([xml](Get-Content -LiteralPath (Join-Path $current 'sq.version') -Raw)).package.metadata
$app = Get-Item -LiteralPath (Join-Path $current 'Monosect.exe')
if ($metadata.id -cne $id -or $metadata.channel -cne $channel -or $metadata.version -cne $version -or
    $metadata.mainExe -cne $app.Name -or $app.VersionInfo.ProductVersion -cne $version) {
    throw "Unexpected installed application identity or version. Expected $id $version ($channel)."
}

$zip = [IO.Compression.ZipFile]::OpenRead($package.FullName)
try {
    foreach ($name in 'Monosect.exe', 'velopack_libc.dll', 'sq.version', 'Squirrel.exe') {
        $installed = if ($name -eq 'Squirrel.exe') { Join-Path $root 'Update.exe' } else { Join-Path $current $name }
        $stream = $zip.GetEntry("lib/app/$name").Open()
        try { $hash = (Get-FileHash -InputStream $stream).Hash } finally { $stream.Dispose() }
        if ($hash -ne (Get-FileHash -LiteralPath $installed).Hash) {
            throw "$installed differs from $($package.Name)."
        }
    }
} finally { $zip.Dispose() }

Invoke-PackageSmokeTest -Stage $current
if (Get-Process -Name Monosect -ErrorAction SilentlyContinue) { throw 'Smoke test left MonoSect running.' }
Write-Host "Verified the installed MonoSect $version application and update package."
