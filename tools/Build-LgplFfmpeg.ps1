param(
    [string]$Msys2Root = "",
    [ValidateRange(1, 64)]
    [int]$Jobs = [Math]::Min([Environment]::ProcessorCount, 8),
    [switch]$ReuseExisting
)

$ErrorActionPreference = "Stop"

$version = "9.0.1"
$sourceUri = "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
$expectedSha256 = "CF38E0E28C7E5605942C4A77755349B0145804A397AF37EB1FB4C77CB237F635"
$configureArguments = @(
    "--disable-static",
    "--enable-shared",
    "--disable-programs",
    "--disable-doc",
    "--disable-debug",
    "--disable-autodetect",
    "--disable-gpl",
    "--disable-nonfree",
    "--disable-version3",
    "--disable-network",
    "--disable-avdevice",
    "--disable-avfilter",
    "--disable-encoders",
    "--disable-muxers"
)

$repositoryRoot = Split-Path -Parent $PSScriptRoot

if([string]::IsNullOrWhiteSpace($Msys2Root))
{
    $candidates = [System.Collections.Generic.List[string]]::new()

    if(-not [string]::IsNullOrWhiteSpace($env:MSYS2_ROOT))
    {
        $candidates.Add($env:MSYS2_ROOT)
    }

    $pkgConfig = Get-Command pkg-config -ErrorAction SilentlyContinue

    if($pkgConfig)
    {
        $binDirectory = Split-Path -Parent $pkgConfig.Source
        $ucrtDirectory = Split-Path -Parent $binDirectory
        $candidates.Add((Split-Path -Parent $ucrtDirectory))
    }

    $candidates.Add((Join-Path $env:SystemDrive "msys64"))
    $Msys2Root = $candidates |
        Where-Object {
            Test-Path -LiteralPath (Join-Path $_ "usr\bin\bash.exe")
        } |
        Select-Object -First 1

    if([string]::IsNullOrWhiteSpace($Msys2Root))
    {
        throw "MSYS2 was not found. Set MSYS2_ROOT or pass -Msys2Root."
    }
}

$cacheRoot = Join-Path $repositoryRoot ".cache"
$sourceCache = Join-Path $cacheRoot "sources"
$archivePath = Join-Path $sourceCache "ffmpeg-$version.tar.xz"
$sourcePath = Join-Path $cacheRoot "ffmpeg-$version"
$installPath = Join-Path $cacheRoot "ffmpeg-lgpl-$version"
$bash = Join-Path $Msys2Root "usr\bin\bash.exe"

function Convert-ToMsysPath([string]$Path)
{
    $fullPath = [System.IO.Path]::GetFullPath($Path).Replace('\', '/')

    if($fullPath -match '^([A-Za-z]):/(.*)$')
    {
        return "/$($Matches[1].ToLowerInvariant())/$($Matches[2])"
    }

    throw "Cannot convert path to an MSYS2 path: $Path"
}

function Remove-CacheDirectory([string]$Path)
{
    if(-not (Test-Path -LiteralPath $Path))
    {
        return
    }

    $resolvedCache = [System.IO.Path]::GetFullPath($cacheRoot)
    $resolvedPath = [System.IO.Path]::GetFullPath($Path)

    if(-not $resolvedPath.StartsWith(
        $resolvedCache + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase))
    {
        throw "Refusing to remove a path outside .cache: $resolvedPath"
    }

    Remove-Item -LiteralPath $resolvedPath -Recurse -Force
}

New-Item -ItemType Directory -Force -Path $sourceCache | Out-Null

if(-not (Test-Path -LiteralPath $archivePath -PathType Leaf) -or
   (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash -ne
       $expectedSha256)
{
    Invoke-WebRequest -Uri $sourceUri -OutFile $archivePath
}

$actualSha256 =
    (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash

if($actualSha256 -ne $expectedSha256)
{
    throw "FFmpeg source SHA-256 mismatch: $actualSha256"
}

if(-not $ReuseExisting)
{
    Remove-CacheDirectory $sourcePath
    Remove-CacheDirectory $installPath

    & tar.exe -xf $archivePath -C $cacheRoot
    if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    if(-not (Test-Path -LiteralPath $bash -PathType Leaf))
    {
        throw "MSYS2 bash was not found: $bash"
    }

    $sourceMsys = Convert-ToMsysPath $sourcePath
    $installMsys = Convert-ToMsysPath $installPath

    if($sourceMsys.Contains("'") -or $installMsys.Contains("'"))
    {
        throw "Build paths containing apostrophes are not supported"
    }

    $configure = @("--prefix=$installMsys") + $configureArguments
    $command =
        "export MSYSTEM=UCRT64 CHERE_INVOKING=1 PATH=/ucrt64/bin:/usr/bin:`$PATH; " +
        "cd '$sourceMsys'; " +
        "./configure $($configure -join ' ') && " +
        "make -j$Jobs && make install"

    & $bash -lc $command
    if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$configHeader = Join-Path $sourcePath "config.h"

if(-not (Test-Path -LiteralPath $configHeader -PathType Leaf))
{
    throw "Configured FFmpeg source was not found: $configHeader"
}

$configText = Get-Content -LiteralPath $configHeader -Raw

foreach($requiredFlag in @(
    '#define CONFIG_GPL 0',
    '#define CONFIG_NONFREE 0',
    '#define CONFIG_VERSION3 0'))
{
    if(-not $configText.Contains($requiredFlag))
    {
        throw "FFmpeg license validation failed: $requiredFlag"
    }
}

$metadataDirectory = Join-Path $installPath "share\miniav"
New-Item -ItemType Directory -Force -Path $metadataDirectory | Out-Null

$buildInfo = @"
FFmpeg version: $version
Official source: $sourceUri
Source SHA-256: $expectedSha256
Source changes: none
License: LGPL 2.1 or later
Linking: shared DLLs
CONFIG_GPL=0
CONFIG_NONFREE=0
CONFIG_VERSION3=0
Configure command:
./configure --prefix=<local-install-prefix> $($configureArguments -join ' ')
"@

Set-Content `
    -LiteralPath (Join-Path $metadataDirectory "FFMPEG_BUILD_INFO.txt") `
    -Value $buildInfo `
    -Encoding utf8

Copy-Item `
    -LiteralPath (Join-Path $sourcePath "COPYING.LGPLv2.1") `
    -Destination (Join-Path $metadataDirectory "FFmpeg-LGPL-2.1.txt") `
    -Force

Write-Output "LGPL-only FFmpeg $version is ready at $installPath"
