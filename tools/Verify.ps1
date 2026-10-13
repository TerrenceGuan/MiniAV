param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Debug",
    [string]$BuildDir = "",
    [switch]$SkipSmoke
)

$ErrorActionPreference = "Stop"

$repositoryRoot = Split-Path -Parent $PSScriptRoot

if([string]::IsNullOrWhiteSpace($BuildDir))
{
    $BuildDir = "build-verify-$($Configuration.ToLowerInvariant())"
}

$buildPath = Join-Path $repositoryRoot $BuildDir

& cmake `
    -S $repositoryRoot `
    -B $buildPath `
    -G Ninja `
    "-DCMAKE_BUILD_TYPE=$Configuration"

if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& cmake --build $buildPath
if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& ctest --test-dir $buildPath --output-on-failure
if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if(-not $SkipSmoke)
{
    $originalAudioDriver = $env:SDL_AUDIODRIVER
    $env:SDL_AUDIODRIVER = "dummy"

    try
    {
        & (Join-Path $buildPath "miniav_probe.exe") `
            (Join-Path $repositoryRoot "samples/BeatTest.mp4")

        if($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    finally
    {
        $env:SDL_AUDIODRIVER = $originalAudioDriver
    }
}

Write-Output "MiniAV $Configuration verification passed."
