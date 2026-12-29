#requires -Version 7.4
# Build monosect-apply-fixture explicitly, then run this with the same local
# build and release directories used by package-release.ps1 -IncludeInstaller.
# The old flat portable ZIP had no updater. Use the verified 3.0.0 full
# package in the new portable layout, without ever running Setup.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$ReleaseDirectory,
    [string]$PreviousDirectory = 'release/GitHub-v3.0.0'
)

$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'The portable upgrade test requires Windows.' }
$version = (Get-Content -LiteralPath (Join-Path $PSScriptRoot '../version.txt') -Raw).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+$' -or [version]$version -le [version]'3.0.0') {
    throw 'The target build must be newer than 3.0.0.'
}
$previous = Get-Item -LiteralPath (Join-Path $PreviousDirectory 'MonoSect.Desktop-3.0.0-win-x64-full.nupkg')
$helper = Get-Item -LiteralPath (Join-Path $BuildDirectory 'monosect-apply-fixture.exe')
$name = "MonoSect.Desktop-$version-win-x64-full.nupkg"
$index = 'releases.win-x64.json'

function Get-PortablePayload([string]$Package, [string]$ExpectedVersion, [string]$StageAt) {
    $zip = [IO.Compression.ZipFile]::OpenRead($Package)
    try {
        $reader = [IO.StreamReader]::new($zip.GetEntry('lib/app/sq.version').Open())
        try { $metadata = ([xml]$reader.ReadToEnd()).package.metadata } finally { $reader.Dispose() }
        if ($metadata.id -cne 'MonoSect.Desktop' -or $metadata.version -cne $ExpectedVersion -or
            $metadata.channel -cne 'win-x64' -or $metadata.mainExe -cne 'Monosect.exe') {
            throw "Unexpected package identity in $Package."
        }
        $hashes = @{}
        foreach ($entry in $zip.Entries) {
            if (!$entry.Name -or !$entry.FullName.StartsWith('lib/app/', [StringComparison]::Ordinal)) { continue }
            $file = $entry.FullName.Substring('lib/app/'.Length)
            if ($file -notmatch '^(?:[\w-][\w.-]*/)*[\w-][\w.-]*$' -or
                ($file -match '\.(exe|dll)$' -and $file -cnotin
                    'Squirrel.exe', 'MonoSect_ExecutionStub.exe', 'Monosect.exe', 'velopack_libc.dll')) {
                throw "Unexpected package path $file."
            }
            $relative = switch -CaseSensitive ($file) {
                'Squirrel.exe' { 'Update.exe' }
                'MonoSect_ExecutionStub.exe' { 'MonoSect.exe' }
                default { "current/$file" }
            }
            $stream = $entry.Open()
            try { $hashes.Add($relative, (Get-FileHash -InputStream $stream).Hash) } finally { $stream.Dispose() }
            if ($StageAt) {
                $destination = Join-Path $StageAt $relative
                [IO.Directory]::CreateDirectory((Split-Path $destination -Parent)) | Out-Null
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $destination)
            }
        }
        foreach ($file in 'Update.exe', 'MonoSect.exe', 'current/Monosect.exe', 'current/velopack_libc.dll') {
            if (!$hashes.ContainsKey($file)) { throw "Missing $file in $Package." }
        }
        return $hashes
    } finally { $zip.Dispose() }
}

$work = [IO.Directory]::CreateTempSubdirectory('monosect-upgrade-').FullName
try {
    $root = [IO.Directory]::CreateDirectory((Join-Path $work 'MonoSect')).FullName
    $feed = [IO.Directory]::CreateDirectory((Join-Path $work 'feed')).FullName
    $current = Join-Path $root 'current'
    $old = Join-Path $work $previous.Name
    [IO.File]::Copy($previous.FullName, $old)
    # The original 3.0.0 release checksum, independent of the local feed.
    if ((Get-FileHash -LiteralPath $old).Hash -ne 'ef08a99fe24bbffa66999c4668531902715958fc692666f02e2d12d3d93f944b') {
        throw 'Expected the GitHub 3.0.0 full package.'
    }
    $before = Get-PortablePayload $old '3.0.0' -StageAt $root
    foreach ($file in $index, $name) {
        Copy-Item -LiteralPath (Join-Path $ReleaseDirectory $file) -Destination $feed
    }
    $package = Get-Item -LiteralPath (Join-Path $feed $name)
    $digest = (Get-FileHash -LiteralPath $package.FullName).Hash.ToLowerInvariant()
    $assets = (Get-Content -LiteralPath (Join-Path $feed $index) -Raw | ConvertFrom-Json).Assets
    if ($assets.Count -ne 1 -or $assets[0].FileName -cne $name -or $assets[0].SHA256 -ne $digest -or
        $assets[0].Size -ne $package.Length -or $assets[0].Type -cne 'Full' -or
        $assets[0].Version -cne $version -or $assets[0].PackageId -cne 'MonoSect.Desktop') {
        throw 'The local feed does not describe the target package.'
    }
    $expected = Get-PortablePayload $package.FullName $version
    foreach ($file in 'Monosect.exe', 'velopack_libc.dll') {
        $binary = Join-Path $BuildDirectory "installed/$file"
        if ($expected["current/$file"] -ne (Get-FileHash -LiteralPath $binary).Hash) {
            throw "The target $file differs from the local build."
        }
    }
    if ($before['Update.exe'] -ne $expected['Update.exe'] -or
        $before['current/velopack_libc.dll'] -ne $expected['current/velopack_libc.dll'] -or
        (Get-Item -LiteralPath (Join-Path $current 'Monosect.exe')).VersionInfo.ProductVersion -cne '3.0.0') {
        throw 'Expected a 3.0.0 fixture and the same pinned Velopack runtime in both packages.'
    }

    [IO.File]::Copy($helper.FullName, (Join-Path $current $helper.Name))
    $profilePath = [IO.Directory]::CreateDirectory((Join-Path $work 'profile')).FullName
    $videos = [IO.Directory]::CreateDirectory((Join-Path $profilePath 'Videos/MonoSect')).FullName
    $output = [IO.Directory]::CreateDirectory((Join-Path $root 'output')).FullName
    $sentinels = (Join-Path $output 'keep.txt'), (Join-Path $videos 'keep.txt')
    $token = [guid]::NewGuid().ToString()
    foreach ($file in $sentinels) { [IO.File]::WriteAllText($file, $token) }
    # Keep the zero-byte portable marker open against deletion throughout
    # the helper, Update.exe and both hooks. Only the children see this TEMP.
    $marker = Join-Path $root '.portable'
    [IO.File]::Open($marker, 'CreateNew').Dispose()
    $guard = [IO.File]::OpenRead($marker)
    try {
        $process = Start-Process -FilePath (Join-Path $current $helper.Name) -WorkingDirectory $current `
            -ArgumentList '--test-portable-upgrade', $digest -WindowStyle Hidden -Wait -PassThru `
            -Environment @{ TEMP = $work; TMP = $work; LOCALAPPDATA = $profilePath; APPDATA = $profilePath; USERPROFILE = $profilePath } `
            -RedirectStandardError (Join-Path $work 'fixture.log')
        try {
            if ($process.ExitCode -ne 0) {
                $message = Get-Content -LiteralPath (Join-Path $work 'fixture.log') -Raw
                throw "Upgrade helper failed ($($process.ExitCode)). $message"
            }
        } finally { $process.Dispose() }
    } finally { $guard.Dispose() }

    foreach ($file in $expected.Keys) {
        if ((Get-FileHash -LiteralPath (Join-Path $root $file)).Hash -ne $expected[$file]) {
            throw "Updated $file differs from $name."
        }
    }
    if (@(Get-ChildItem -LiteralPath $current -Recurse -File -Force).Count -ne ($expected.Count - 2) -or
        (Get-Item -LiteralPath (Join-Path $current 'Monosect.exe')).VersionInfo.ProductVersion -cne $version -or
        !(Test-Path -LiteralPath $marker -PathType Leaf)) {
        throw 'Unexpected stale files, version or portable marker after the update.'
    }
    foreach ($file in $sentinels) {
        if ([IO.File]::ReadAllText($file) -cne $token) { throw "The update changed $file." }
    }
    Write-Host "Portable 3.0.0 to $version passed. Verified $($expected.Count) payload files and preserved output."
} finally {
    $resolved = (Resolve-Path -LiteralPath $work).Path
    if ($resolved -eq $work -and (Split-Path $resolved -Leaf) -like 'monosect-upgrade-*' -and
        (Split-Path $resolved -Parent) -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath())) {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
