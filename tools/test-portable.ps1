#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ToolsDirectory,
    [string]$BuildDirectory = 'build',
    [string]$ReleaseDirectory = 'release',
    [switch]$UseSoftwareOpenGl
)

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/package-smoke.ps1"
$version = (Get-Content -LiteralPath (Join-Path $PSScriptRoot '../version.txt') -Raw).Trim()
$portable = Get-Item -LiteralPath (Join-Path $ReleaseDirectory "Monosect-$version-portable.zip")
$package = Get-Item -LiteralPath (Join-Path $ReleaseDirectory "MonoSect.Desktop-$version-win-x64-full.nupkg")
$work = [IO.Directory]::CreateTempSubdirectory('monosect-portable-').FullName
try {
    [IO.Compression.ZipFile]::ExtractToDirectory($portable.FullName, $work)
    $files = [Collections.Generic.Dictionary[string, IO.FileInfo]]::new([StringComparer]::Ordinal)
    foreach ($file in Get-ChildItem -LiteralPath $work -Recurse -File -Force) {
        $files.Add([IO.Path]::GetRelativePath($work, $file.FullName).Replace('\', '/'), $file)
    }
    $marker = 'MonoSect/.portable'
    if (!$files.ContainsKey($marker) -or $files[$marker].Length -ne 0) { throw 'Missing or invalid Velopack portable marker.' }
    $files.Remove($marker) | Out-Null
    $binaries = @('MonoSect.exe', 'Update.exe', 'current/Monosect.exe', 'current/velopack_libc.dll')
    foreach ($name in $binaries + 'current/sq.version') {
        if (!$files["MonoSect/$name"].Length) { throw "Missing or empty portable file: $name" }
    }

    # Velopack promotes the launcher and updater to the portable root. All other
    # files, including sq.version, must match the exact payload used for updates.
    $zip = [IO.Compression.ZipFile]::OpenRead($package.FullName)
    try {
        foreach ($entry in $zip.Entries) {
            if (!$entry.Name -or !$entry.FullName.StartsWith('lib/app/', [StringComparison]::Ordinal)) { continue }
            $path = $entry.FullName.Substring('lib/app/'.Length)
            $name = switch -CaseSensitive ($path) {
                'MonoSect_ExecutionStub.exe' { 'MonoSect.exe' }
                'Squirrel.exe' { 'Update.exe' }
                default { "current/$path" }
            }
            if ($name -match '\.(exe|dll)$' -and $name -cnotin $binaries) { throw "Unexpected portable binary: $name" }
            $file = $files["MonoSect/$name"]
            if (!$file) { throw "Missing portable file: $name" }
            $stream = $entry.Open()
            try { $hash = (Get-FileHash -InputStream $stream).Hash } finally { $stream.Dispose() }
            if ($hash -ne (Get-FileHash -LiteralPath $file.FullName).Hash) {
                throw "Portable $name differs from $($package.Name)."
            }
            $files.Remove("MonoSect/$name") | Out-Null
        }
        if ($files.Count) { throw "Unexpected portable files: $($files.Keys -join ', ')" }
    } finally { $zip.Dispose() }

    # The root launcher returns before the GUI finishes. Check the application exit code directly.
    Invoke-PackageSmokeTest -Stage (Join-Path $work 'MonoSect/current')
    Write-Host "Verified the extracted MonoSect $version portable application and update package."
} finally {
    $resolved = (Resolve-Path -LiteralPath $work).Path
    if ($resolved -eq $work -and (Split-Path $resolved -Parent) -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath())) {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
