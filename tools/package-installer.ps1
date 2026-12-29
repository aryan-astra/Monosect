#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$StagePath,
    [Parameter(Mandatory)][string]$Destination,
    [string]$VpkArchive
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$version = (Get-Content -LiteralPath (Join-Path $repo 'version.txt') -Raw).Trim()
if ($version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Invalid version.txt' }
$stage = (Resolve-Path -LiteralPath $StagePath).Path
$manifest = Get-Content -LiteralPath (Join-Path $stage 'build-manifest.json') -Raw | ConvertFrom-Json
$app = Get-Item -LiteralPath (Join-Path $stage 'Monosect.exe')
if ($app.VersionInfo.ProductVersion -cne $version -or $manifest.version -cne $version) {
    throw "Expected a staged MonoSect $version build and matching manifest."
}

# The release is statically linked. Never ship the smoke test's media tools or Mesa drivers.
$binaries = @('Monosect.exe', 'velopack_libc.dll')
$required = $binaries + @('Monosect-icon-square.png', 'Monosect-full-logo.png', 'LICENSE',
    'THIRD_PARTY_NOTICES.md', 'build-manifest.json')
foreach ($name in $required) {
    if (!(Get-Item -LiteralPath (Join-Path $stage $name)).Length) { throw "Empty staged file: $name" }
}
foreach ($file in Get-ChildItem -LiteralPath $stage -Recurse -Force -File) {
    if ($file.Extension -in '.exe', '.dll' -and [IO.Path]::GetRelativePath($stage, $file.FullName) -cnotin $binaries) {
        throw "Unexpected staged binary: $($file.FullName)"
    }
}

$id = 'MonoSect.Desktop'
$channel = 'win-x64'
$setupName = "$id-$channel-Setup.exe"
$packageName = "$id-$version-$channel-full.nupkg"
$feedName = "releases.$channel.json"
$portableName = "Monosect-$version-portable.zip"
$assets = @($portableName, $setupName, $packageName, $feedName)
$output = [IO.Path]::GetFullPath($Destination, $PWD.Path)
foreach ($name in $assets) {
    if (Test-Path -LiteralPath (Join-Path $output $name)) { throw "Release asset already exists: $name" }
}

$work = [IO.Directory]::CreateTempSubdirectory('monosect-vpk-').FullName
try {
    # Extract a fresh copy of the verified CLI. No global tool or previous releases are used.
    $toolVersion = '1.2.161'
    $toolHash = '2b56ce117f803fc70c103cb423bd040e395e40370f6ff6e10818e9ff9c26a323'
    if (!$VpkArchive) {
        $VpkArchive = Join-Path $work "vpk.$toolVersion.nupkg"
        Invoke-WebRequest -Uri "https://github.com/velopack/velopack/releases/download/$toolVersion/vpk.$toolVersion.nupkg" -OutFile $VpkArchive
    }
    $tool = (Resolve-Path -LiteralPath $VpkArchive).Path
    if ((Get-FileHash -LiteralPath $tool -Algorithm SHA256).Hash -ne $toolHash) { throw "Unexpected vpk $toolVersion SHA-256." }
    [IO.Compression.ZipFile]::ExtractToDirectory($tool, (Join-Path $work 'cli'))
    $cli = Join-Path $work 'cli/tools/net8.0/any/vpk.dll'
    $packages = [IO.Directory]::CreateDirectory((Join-Path $work 'packages')).FullName

    # The managed entry-point check cannot inspect the native C++ startup hook.
    & dotnet exec --roll-forward Major $cli --skip-updates --legacyConsole pack `
        --packId $id --packTitle MonoSect --packAuthors 'MonoSect contributors' --mainExe Monosect.exe `
        --packVersion $version --packDir $stage --outputDir $packages --channel $channel --runtime $channel `
        --icon (Join-Path $repo 'resources/Monosect.ico') --skipVeloAppCheck --delta none | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "vpk pack failed with exit code $LASTEXITCODE." }

    $feed = Get-Content -LiteralPath (Join-Path $packages $feedName) -Raw | ConvertFrom-Json
    if ($feed.Assets -isnot [array] -or $feed.Assets.Count -ne 1) { throw 'Expected one full update.' }
    $asset = $feed.Assets[0]
    $package = Get-Item -LiteralPath (Join-Path $packages $packageName)
    if ($asset.Type -cne 'Full' -or $asset.PackageId -cne $id -or $asset.Version -cne $version -or
        $asset.FileName -cne $packageName -or $package.Length -ne $asset.Size -or
        (Get-FileHash -LiteralPath $package.FullName -Algorithm SHA256).Hash -ne $asset.SHA256) {
        throw "Update feed does not match $packageName."
    }

    $zip = [IO.Compression.ZipFile]::OpenRead($package.FullName)
    try {
        $reader = [IO.StreamReader]::new($zip.GetEntry("$id.nuspec").Open())
        try { $metadata = ([xml]$reader.ReadToEnd()).package.metadata } finally { $reader.Dispose() }
        if ($metadata.id -cne $id -or $metadata.version -cne $version -or $metadata.mainExe -cne 'Monosect.exe' -or
            $metadata.channel -cne $channel -or $metadata.rid -cne $channel -or $metadata.machineArchitecture -cne 'x64') {
            throw "Unexpected package identity, version or runtime in $packageName."
        }
        foreach ($name in $required + @('Squirrel.exe', 'MonoSect_ExecutionStub.exe', 'sq.version')) {
            if (!$zip.GetEntry("lib/app/$name").Length) { throw "Missing $name in $packageName." }
        }
        foreach ($name in $binaries) {
            $stream = $zip.GetEntry("lib/app/$name").Open()
            try { $hash = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash } finally { $stream.Dispose() }
            if ($hash -ne (Get-FileHash -LiteralPath (Join-Path $stage $name) -Algorithm SHA256).Hash) {
                throw "Packaged $name differs from the staged build."
            }
        }
    } finally { $zip.Dispose() }

    $setup = Get-Item -LiteralPath (Join-Path $packages $setupName)
    $pe = [Reflection.PortableExecutable.PEReader]::new($setup.OpenRead())
    try {
        if ($pe.PEHeaders.CoffHeader.Machine.ToString() -ne 'Amd64') { throw 'Expected an x64 installer.' }
    } finally { $pe.Dispose() }

    # Give the updater its own root even when users extract directly into a shared folder.
    # ZipFile preserves Velopack's empty .portable marker and the native launcher.
    $portable = Join-Path $work 'MonoSect'
    [IO.Compression.ZipFile]::ExtractToDirectory((Join-Path $packages "$id-$channel-Portable.zip"), $portable)
    [IO.Compression.ZipFile]::CreateFromDirectory($portable, (Join-Path $packages $portableName),
        [IO.Compression.CompressionLevel]::Optimal, $true)

    [IO.Directory]::CreateDirectory($output) | Out-Null
    foreach ($name in $assets) {
        [IO.File]::Copy((Join-Path $packages $name), (Join-Path $output $name))
        $name
    }
} finally {
    # Only remove the private directory created by this invocation.
    $resolved = (Resolve-Path -LiteralPath $work).Path
    if ($resolved -eq $work -and (Split-Path $resolved -Parent) -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath())) {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
