param(
    [string]$BuildDir = "build-diagnostics-release",
    [string]$Media = "samples/Test96.mp4",
    [ValidateRange(1, 10000)]
    [int]$Iterations = 3,
    [ValidateSet("eof", "stop", "pause-stop", "seek-stop")]
    [string]$Scenario = "eof",
    [ValidateRange(100, 60000)]
    [int]$SampleIntervalMilliseconds = 1000,
    [string]$OutputDir = "",
    [switch]$UseSystemAudio
)

$ErrorActionPreference = "Stop"

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$buildPath = [System.IO.Path]::GetFullPath(
    (Join-Path $repositoryRoot $BuildDir))
$mediaPath = [System.IO.Path]::GetFullPath(
    (Join-Path $repositoryRoot $Media))
$executable = Join-Path $buildPath "miniav_stability.exe"

if(-not (Test-Path -LiteralPath $executable -PathType Leaf))
{
    throw "Diagnostic executable not found: $executable"
}

if(-not (Test-Path -LiteralPath $mediaPath -PathType Leaf))
{
    throw "Media file not found: $mediaPath"
}

if([string]::IsNullOrWhiteSpace($OutputDir))
{
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutputDir = Join-Path $repositoryRoot "artifacts/diagnostics/$stamp-$Scenario"
}
elseif(-not [System.IO.Path]::IsPathRooted($OutputDir))
{
    $OutputDir = Join-Path $repositoryRoot $OutputDir
}

$outputPath = [System.IO.Path]::GetFullPath($OutputDir)
New-Item -ItemType Directory -Force -Path $outputPath | Out-Null

$stdoutPath = Join-Path $outputPath "runner.stdout.log"
$stderrPath = Join-Path $outputPath "runner.stderr.log"
$csvPath = Join-Path $outputPath "process-samples.csv"
$summaryPath = Join-Path $outputPath "summary.md"

$originalAudioDriver = $env:SDL_AUDIODRIVER

if(-not $UseSystemAudio)
{
    $env:SDL_AUDIODRIVER = "dummy"
}

try
{
    $quotedMedia = '"' + $mediaPath.Replace('"', '\"') + '"'

    $process = Start-Process `
        -FilePath $executable `
        -ArgumentList @($quotedMedia, [string]$Iterations, $Scenario) `
        -RedirectStandardOutput $stdoutPath `
        -RedirectStandardError $stderrPath `
        -NoNewWindow `
        -PassThru

    $samples = [System.Collections.Generic.List[object]]::new()
    $logicalProcessors = [Environment]::ProcessorCount
    $previousCpuSeconds = 0.0
    $previousSampleTime = Get-Date
    $startedAt = $previousSampleTime

    while(-not $process.HasExited)
    {
        Start-Sleep -Milliseconds $SampleIntervalMilliseconds

        try
        {
            $process.Refresh()

            if($process.HasExited)
            {
                break
            }

            $now = Get-Date
            $cpuSeconds = $process.TotalProcessorTime.TotalSeconds
            $sampleSeconds = ($now - $previousSampleTime).TotalSeconds
            $cpuPercent = 0.0

            if($sampleSeconds -gt 0)
            {
                $cpuPercent =
                    (($cpuSeconds - $previousCpuSeconds) / $sampleSeconds) *
                    100.0 / $logicalProcessors
            }

            $samples.Add([pscustomobject]@{
                Timestamp = $now.ToString("o")
                ElapsedSeconds = [math]::Round(($now - $startedAt).TotalSeconds, 3)
                CpuPercentNormalized = [math]::Round($cpuPercent, 3)
                CpuTotalSeconds = [math]::Round($cpuSeconds, 3)
                WorkingSetBytes = $process.WorkingSet64
                PrivateBytes = $process.PrivateMemorySize64
                ThreadCount = $process.Threads.Count
                HandleCount = $process.HandleCount
            })

            $previousCpuSeconds = $cpuSeconds
            $previousSampleTime = $now
        }
        catch [System.InvalidOperationException]
        {
            break
        }
    }

    $process.WaitForExit()
    $exitCode = $process.ExitCode
    $samples | Export-Csv -LiteralPath $csvPath -NoTypeInformation -Encoding utf8

    if($samples.Count -eq 0)
    {
        throw "No process samples were captured"
    }

    $first = $samples[0]
    $last = $samples[$samples.Count - 1]
    $maxWorkingSet = ($samples | Measure-Object WorkingSetBytes -Maximum).Maximum
    $maxPrivateBytes = ($samples | Measure-Object PrivateBytes -Maximum).Maximum
    $maxThreads = ($samples | Measure-Object ThreadCount -Maximum).Maximum
    $averageCpu = ($samples | Measure-Object CpuPercentNormalized -Average).Average
    $workingSetDelta = $last.WorkingSetBytes - $first.WorkingSetBytes

    $totalElapsed = [double]$last.ElapsedSeconds
    $warmupSeconds = if($totalElapsed -ge 120.0) { 60.0 } else { 0.0 }
    $trendSamples = @(
        $samples | Where-Object {
            [double]$_.ElapsedSeconds -ge $warmupSeconds
        })

    $windowCount = [math]::Min(
        [math]::Max(
            [int](60000 / $SampleIntervalMilliseconds),
            1),
        [math]::Max([int]($trendSamples.Count / 3), 1))

    $firstWindowAverage =
        ($trendSamples |
            Select-Object -First $windowCount |
            Measure-Object WorkingSetBytes -Average).Average
    $lastWindowAverage =
        ($trendSamples |
            Select-Object -Last $windowCount |
            Measure-Object WorkingSetBytes -Average).Average
    $windowAverageDelta = $lastWindowAverage - $firstWindowAverage

    $sumX = 0.0
    $sumY = 0.0
    $sumXY = 0.0
    $sumX2 = 0.0

    foreach($sample in $trendSamples)
    {
        $x = [double]$sample.ElapsedSeconds
        $y = [double]$sample.WorkingSetBytes
        $sumX += $x
        $sumY += $y
        $sumXY += $x * $y
        $sumX2 += $x * $x
    }

    $trendDenominator =
        $trendSamples.Count * $sumX2 - $sumX * $sumX
    $workingSetSlopeBytesPerSecond = 0.0

    if($trendDenominator -ne 0.0)
    {
        $workingSetSlopeBytesPerSecond =
            ($trendSamples.Count * $sumXY - $sumX * $sumY) /
            $trendDenominator
    }

    $runnerSummary = Select-String `
        -LiteralPath $stdoutPath `
        -Pattern "^DIAGNOSTIC_SUMMARY" |
        Select-Object -Last 1 -ExpandProperty Line

    $audioDriverName =
        if($UseSystemAudio) { "system default" } else { "dummy" }

    $summary = @"
# MiniAV diagnostic run

- Timestamp: $(Get-Date -Format "yyyy-MM-dd HH:mm:ss K")
- Scenario: $Scenario
- Iterations: $Iterations
- Media: $mediaPath
- Sample interval: $SampleIntervalMilliseconds ms
- SDL audio driver: $audioDriverName
- Process exit code: $exitCode
- Samples: $($samples.Count)
- Average normalized CPU: $([math]::Round($averageCpu, 3))%
- Peak Working Set: $maxWorkingSet bytes
- Peak private bytes: $maxPrivateBytes bytes
- Working Set first-to-last delta: $workingSetDelta bytes
- Working Set warmup excluded: $warmupSeconds seconds
- First/last window size: $windowCount samples
- First-to-last window average delta: $([math]::Round($windowAverageDelta, 3)) bytes
- Working Set linear slope after warmup: $([math]::Round($workingSetSlopeBytesPerSecond, 3)) bytes/second
- Peak thread count: $maxThreads
- Runner summary: $runnerSummary

Queue byte metrics describe tracked payload estimates. They are not the process Working Set. `sumQueuePeaksBytes` is the sum of each queue's individual peak and is not a simultaneous global peak.
"@

    Set-Content -LiteralPath $summaryPath -Value $summary -Encoding utf8

    if($exitCode -ne 0)
    {
        throw "Diagnostic runner failed with exit code $exitCode. See $stderrPath"
    }

    Write-Output "Diagnostics written to $outputPath"
}
finally
{
    $env:SDL_AUDIODRIVER = $originalAudioDriver
}
