param(
    [ValidateSet("Release")]
    [string]$Configuration = "Release",
    [string]$Msys2Root = "",
    [string]$FfmpegPrefix = "",
    [string]$ImGuiSourceDir = "",
    [string]$BuildDir = "build-portable",
    [string]$OutputDir = "artifacts"
)

$ErrorActionPreference = "Stop"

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
            Test-Path -LiteralPath (Join-Path $_ "ucrt64\bin\cmake.exe")
        } |
        Select-Object -First 1

    if([string]::IsNullOrWhiteSpace($Msys2Root))
    {
        throw "MSYS2 was not found. Set MSYS2_ROOT or pass -Msys2Root."
    }
}

if([string]::IsNullOrWhiteSpace($FfmpegPrefix))
{
    $FfmpegPrefix = Join-Path $repositoryRoot ".cache\ffmpeg-lgpl-9.0.1"
}

function Resolve-RepositoryPath([string]$Path)
{
    if([System.IO.Path]::IsPathRooted($Path))
    {
        return [System.IO.Path]::GetFullPath($Path)
    }

    return [System.IO.Path]::GetFullPath((Join-Path $repositoryRoot $Path))
}

function Remove-RepositoryDirectory([string]$Path)
{
    if(-not (Test-Path -LiteralPath $Path))
    {
        return
    }

    $root = [System.IO.Path]::GetFullPath($repositoryRoot)
    $resolved = [System.IO.Path]::GetFullPath($Path)

    if(-not $resolved.StartsWith(
        $root + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase))
    {
        throw "Refusing to remove a path outside the repository: $resolved"
    }

    Remove-Item -LiteralPath $resolved -Recurse -Force
}

$ffmpegRoot = [System.IO.Path]::GetFullPath($FfmpegPrefix)
$ffmpegBin = Join-Path $ffmpegRoot "bin"
$ffmpegPkgConfig = Join-Path $ffmpegRoot "lib\pkgconfig"
$ffmpegBuildInfo =
    Join-Path $ffmpegRoot "share\miniav\FFMPEG_BUILD_INFO.txt"
$runtimeBin = Join-Path $Msys2Root "ucrt64\bin"
$runtimePkgConfig = Join-Path $Msys2Root "ucrt64\lib\pkgconfig"
$objdump = Join-Path $runtimeBin "objdump.exe"
$cmake = Join-Path $runtimeBin "cmake.exe"
$ctest = Join-Path $runtimeBin "ctest.exe"
$buildPath = Resolve-RepositoryPath $BuildDir
$artifactRoot = Resolve-RepositoryPath $OutputDir
$packageName = "MiniAV-0.1.0-windows-x64"
$packagePath = Join-Path $artifactRoot $packageName
$zipPath = Join-Path $artifactRoot "$packageName.zip"

foreach($requiredPath in @(
    $ffmpegBin,
    $ffmpegPkgConfig,
    $ffmpegBuildInfo,
    $runtimeBin,
    $objdump,
    $cmake,
    $ctest))
{
    if(-not (Test-Path -LiteralPath $requiredPath))
    {
        throw "Required release dependency was not found: $requiredPath"
    }
}

$buildInfoText = Get-Content -LiteralPath $ffmpegBuildInfo -Raw

foreach($requiredFlag in @(
    'CONFIG_GPL=0',
    'CONFIG_NONFREE=0',
    'CONFIG_VERSION3=0'))
{
    if(-not $buildInfoText.Contains($requiredFlag))
    {
        throw "Refusing to package FFmpeg without $requiredFlag"
    }
}

Remove-RepositoryDirectory $buildPath
Remove-RepositoryDirectory $packagePath

if(Test-Path -LiteralPath $zipPath)
{
    Remove-Item -LiteralPath $zipPath -Force
}

New-Item -ItemType Directory -Force -Path $artifactRoot | Out-Null

$oldPkgConfigPath = $env:PKG_CONFIG_PATH
$env:PKG_CONFIG_PATH = "$ffmpegPkgConfig;$runtimePkgConfig"

try
{
    $configureCommand = @(
        "-S", $repositoryRoot,
        "-B", $buildPath,
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=$Configuration",
        "-DBUILD_TESTING=ON",
        "-DMINIAV_TEST_FFMPEG_BIN_DIR=$ffmpegBin"
    )

    if(-not [string]::IsNullOrWhiteSpace($ImGuiSourceDir))
    {
        $resolvedImGuiSource = Resolve-RepositoryPath $ImGuiSourceDir

        if(-not (Test-Path -LiteralPath $resolvedImGuiSource -PathType Container))
        {
            throw "Dear ImGui source directory was not found: $resolvedImGuiSource"
        }

        $configureCommand +=
            "-DFETCHCONTENT_SOURCE_DIR_IMGUI=$resolvedImGuiSource"
    }

    & $cmake @configureCommand
    if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    & $cmake --build $buildPath
    if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $oldPath = $env:Path
    $env:Path = "$ffmpegBin;$runtimeBin;$env:SystemRoot\System32;$env:SystemRoot"

    try
    {
        & $ctest --test-dir $buildPath --output-on-failure
        if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    finally
    {
        $env:Path = $oldPath
    }
}
finally
{
    $env:PKG_CONFIG_PATH = $oldPkgConfigPath
}

New-Item -ItemType Directory -Force -Path $packagePath | Out-Null

$executable = Join-Path $buildPath "MiniAV.exe"
Copy-Item -LiteralPath $executable -Destination $packagePath

$searchDirectories = @($buildPath, $ffmpegBin, $runtimeBin)
$systemDllPattern =
    '^(api-ms-win-.*|ext-ms-win-.*|kernel32|user32|gdi32|shell32|comdlg32|' +
    'ole32|oleaut32|advapi32|ws2_32|bcrypt|secur32|winmm|imm32|setupapi|' +
    'version|dwmapi|ntdll|msvcrt|ucrtbase)\.dll$'
$pending = [System.Collections.Generic.Queue[string]]::new()
$processed = [System.Collections.Generic.HashSet[string]]::new(
    [System.StringComparer]::OrdinalIgnoreCase)
$pending.Enqueue((Join-Path $packagePath "MiniAV.exe"))

while($pending.Count -gt 0)
{
    $binary = $pending.Dequeue()
    $key = [System.IO.Path]::GetFileName($binary)

    if(-not $processed.Add($key))
    {
        continue
    }

    $dependencyLines = & $objdump -p $binary |
        Select-String 'DLL Name:'

    if($LASTEXITCODE -ne 0)
    {
        throw "objdump failed for $binary"
    }

    foreach($line in $dependencyLines)
    {
        $dependency = ($line.Line -split 'DLL Name:', 2)[1].Trim()

        if($dependency -match $systemDllPattern)
        {
            continue
        }

        $source = $null

        foreach($directory in $searchDirectories)
        {
            $candidate = Join-Path $directory $dependency

            if(Test-Path -LiteralPath $candidate -PathType Leaf)
            {
                $source = $candidate
                break
            }
        }

        if($null -eq $source)
        {
            throw "Non-system DLL could not be resolved: $dependency"
        }

        $destination = Join-Path $packagePath $dependency

        if(-not (Test-Path -LiteralPath $destination))
        {
            Copy-Item -LiteralPath $source -Destination $destination
        }

        $pending.Enqueue($destination)
    }
}

Copy-Item -LiteralPath (Join-Path $repositoryRoot "README.md") -Destination $packagePath
Copy-Item -LiteralPath (Join-Path $repositoryRoot "LICENSE") -Destination $packagePath
New-Item `
    -ItemType Directory `
    -Force `
    -Path (Join-Path $packagePath "docs\images") | Out-Null
Copy-Item `
    -LiteralPath (Join-Path $repositoryRoot "docs\images\miniav-player.png") `
    -Destination (Join-Path $packagePath "docs\images\miniav-player.png")
Copy-Item `
    -LiteralPath (Join-Path $repositoryRoot "THIRD_PARTY_NOTICES.md") `
    -Destination $packagePath
Copy-Item `
    -LiteralPath (Join-Path $repositoryRoot "samples\BeatTest.mp4") `
    -Destination (Join-Path $packagePath "BeatTest.mp4")
Copy-Item `
    -LiteralPath (Join-Path $repositoryRoot "licenses") `
    -Destination $packagePath `
    -Recurse
Copy-Item `
    -LiteralPath $ffmpegBuildInfo `
    -Destination (Join-Path $packagePath "licenses\FFMPEG_BUILD_INFO.txt") `
    -Force

$hashLines = Get-ChildItem -LiteralPath $packagePath -File -Recurse |
    Sort-Object FullName |
    ForEach-Object {
        $relative = $_.FullName.Substring($packagePath.Length + 1).Replace('\', '/')
        $hash = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
        "$hash  $relative"
    }

Set-Content `
    -LiteralPath (Join-Path $packagePath "SHA256SUMS.txt") `
    -Value $hashLines `
    -Encoding ascii

$originalAudioDriver = $env:SDL_AUDIODRIVER
$originalPath = $env:Path
$env:SDL_AUDIODRIVER = "dummy"
$env:Path = "$packagePath;$env:SystemRoot\System32;$env:SystemRoot"

try
{
    & (Join-Path $packagePath "MiniAV.exe") `
        --diagnostic-media (Join-Path $packagePath "BeatTest.mp4") `
        --diagnostic-cycles 1 `
        --diagnostic-play-ms 250 `
        --diagnostic-settle-ms 250

    if($LASTEXITCODE -ne 0)
    {
        throw "Portable package smoke test failed with exit code $LASTEXITCODE"
    }

}
finally
{
    $env:SDL_AUDIODRIVER = $originalAudioDriver
    $env:Path = $originalPath
}

Compress-Archive -LiteralPath $packagePath -DestinationPath $zipPath

Write-Output "Portable directory: $packagePath"
Write-Output "Portable ZIP: $zipPath"
Write-Output "ZIP SHA-256: $((Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash)"
