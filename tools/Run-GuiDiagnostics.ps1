param(
    [string]$BuildDir = "build-r5-release",
    [string]$Media = "samples/BeatTest.mp4",
    [ValidateRange(0, 10000)]
    [int]$Cycles = 30,
    [ValidateRange(1, 3600000)]
    [int]$PlayMilliseconds = 500,
    [ValidateRange(0, 3600000)]
    [int]$IdleMilliseconds = 0,
    [ValidateRange(0, 3600000)]
    [int]$SettleMilliseconds = 5000,
    [ValidateRange(50, 60000)]
    [int]$SampleIntervalMilliseconds = 250,
    [ValidateRange(30, 7200)]
    [int]$TimeoutSeconds = 900,
    [string]$OutputDir = "",
    [switch]$UseSystemAudio
)

$ErrorActionPreference = "Stop"

function Get-AverageMetric
{
    param(
        [object[]]$Samples,
        [string]$PropertyName
    )

    if($Samples.Count -eq 0)
    {
        return $null
    }

    return ($Samples |
        Measure-Object -Property $PropertyName -Average).Average
}

if($Cycles -eq 0 -and $IdleMilliseconds -eq 0)
{
    throw "Cycles and IdleMilliseconds cannot both be zero"
}

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$buildPath = [System.IO.Path]::GetFullPath(
    (Join-Path $repositoryRoot $BuildDir))
$executable = Join-Path $buildPath "MiniAV.exe"

if(-not (Test-Path -LiteralPath $executable -PathType Leaf))
{
    throw "GUI executable not found: $executable"
}

$mediaPath = ""

if($Cycles -gt 0)
{
    if($Media.StartsWith('http://', [System.StringComparison]::Ordinal))
    {
        $mediaPath = $Media
    }
    elseif($Media.Contains('://'))
    {
        throw "Only http:// URLs or local media paths are supported: $Media"
    }
    else
    {
        $mediaPath = [System.IO.Path]::GetFullPath(
            (Join-Path $repositoryRoot $Media))

        if(-not (Test-Path -LiteralPath $mediaPath -PathType Leaf))
        {
            throw "Media file not found: $mediaPath"
        }
    }
}

if([string]::IsNullOrWhiteSpace($OutputDir))
{
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutputDir = Join-Path $repositoryRoot "artifacts/diagnostics/$stamp-gui"
}
elseif(-not [System.IO.Path]::IsPathRooted($OutputDir))
{
    $OutputDir = Join-Path $repositoryRoot $OutputDir
}

$outputPath = [System.IO.Path]::GetFullPath($OutputDir)
New-Item -ItemType Directory -Force -Path $outputPath | Out-Null

$stdoutPath = Join-Path $outputPath "gui.stdout.log"
$stderrPath = Join-Path $outputPath "gui.stderr.log"
$csvPath = Join-Path $outputPath "process-samples.csv"
$summaryPath = Join-Path $outputPath "summary.md"

$arguments = @()

if($Cycles -gt 0)
{
    $arguments += @(
        "--diagnostic-media",
        ('"' + $mediaPath.Replace('"', '\"') + '"'),
        "--diagnostic-cycles",
        [string]$Cycles,
        "--diagnostic-play-ms",
        [string]$PlayMilliseconds,
        "--diagnostic-settle-ms",
        [string]$SettleMilliseconds
    )
}

if($IdleMilliseconds -gt 0)
{
    $arguments += @(
        "--diagnostic-idle-ms",
        [string]$IdleMilliseconds
    )
}

$originalAudioDriver = $env:SDL_AUDIODRIVER

if(-not $UseSystemAudio)
{
    $env:SDL_AUDIODRIVER = "dummy"
}

$process = $null

try
{
    $process = Start-Process `
        -FilePath $executable `
        -ArgumentList $arguments `
        -RedirectStandardOutput $stdoutPath `
        -RedirectStandardError $stderrPath `
        -WindowStyle Hidden `
        -PassThru

    $samples = [System.Collections.Generic.List[object]]::new()
    $logicalProcessors = [Environment]::ProcessorCount
    $process.Refresh()
    $previousCpuSeconds = $process.TotalProcessorTime.TotalSeconds
    $previousSampleTime = Get-Date
    $startedAt = $previousSampleTime
    $timedOut = $false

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

            if(($now - $startedAt).TotalSeconds -ge $TimeoutSeconds)
            {
                $timedOut = $true
                $process.Kill()
                break
            }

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
    $exitCode = if($timedOut) { -1 } else { $process.ExitCode }
    $samples | Export-Csv -LiteralPath $csvPath -NoTypeInformation -Encoding utf8

    if($samples.Count -eq 0)
    {
        throw "No GUI process samples were captured"
    }

    $first = $samples[0]
    $last = $samples[$samples.Count - 1]
    $maxWorkingSet = ($samples | Measure-Object WorkingSetBytes -Maximum).Maximum
    $maxPrivateBytes = ($samples | Measure-Object PrivateBytes -Maximum).Maximum
    $maxThreads = ($samples | Measure-Object ThreadCount -Maximum).Maximum
    $maxHandles = ($samples | Measure-Object HandleCount -Maximum).Maximum
    $averageCpu = ($samples | Measure-Object CpuPercentNormalized -Average).Average
    $idleSeconds = [double]$IdleMilliseconds / 1000.0
    $settleSeconds = [double]$SettleMilliseconds / 1000.0
    $totalElapsed = [double]$last.ElapsedSeconds
    $settleStartSeconds = [math]::Max(
        $idleSeconds,
        $totalElapsed - $settleSeconds)
    $idleSamples = @(
        $samples | Where-Object {
            $idleSeconds -gt 0.0 -and
            [double]$_.ElapsedSeconds -le $idleSeconds
        })
    $playbackSamples = @(
        $samples | Where-Object {
            [double]$_.ElapsedSeconds -gt $idleSeconds -and
            ($settleSeconds -le 0.0 -or
             [double]$_.ElapsedSeconds -lt $settleStartSeconds)
        })
    $phaseWindowSeconds = [math]::Max(
        1.0,
        [math]::Min(5.0, [math]::Min($idleSeconds, $settleSeconds) / 2.0))
    $idleBaselineSamples = @(
        $samples | Where-Object {
            $idleSeconds -gt 0.0 -and
            [double]$_.ElapsedSeconds -ge
                [math]::Max(0.0, $idleSeconds - $phaseWindowSeconds) -and
            [double]$_.ElapsedSeconds -le $idleSeconds
        })
    $settleBaselineSamples = @(
        $samples | Where-Object {
            $settleSeconds -gt 0.0 -and
            [double]$_.ElapsedSeconds -ge
                [math]::Max(
                    $settleStartSeconds,
                    $totalElapsed - 0.75 - $phaseWindowSeconds) -and
            [double]$_.ElapsedSeconds -le $totalElapsed - 0.75
        })
    $idleAverageCpu = if($idleSamples.Count -gt 0) {
        ($idleSamples |
            Measure-Object CpuPercentNormalized -Average).Average
    } else { $null }
    $playbackAverageCpu = if($playbackSamples.Count -gt 0) {
        ($playbackSamples |
            Measure-Object CpuPercentNormalized -Average).Average
    } else { $null }
    $idleBaselineWorkingSet =
        Get-AverageMetric $idleBaselineSamples "WorkingSetBytes"
    $settleBaselineWorkingSet =
        Get-AverageMetric $settleBaselineSamples "WorkingSetBytes"
    $idleBaselinePrivateBytes =
        Get-AverageMetric $idleBaselineSamples "PrivateBytes"
    $settleBaselinePrivateBytes =
        Get-AverageMetric $settleBaselineSamples "PrivateBytes"
    $idleBaselineThreads =
        Get-AverageMetric $idleBaselineSamples "ThreadCount"
    $settleBaselineThreads =
        Get-AverageMetric $settleBaselineSamples "ThreadCount"
    $idleBaselineHandles =
        Get-AverageMetric $idleBaselineSamples "HandleCount"
    $settleBaselineHandles =
        Get-AverageMetric $settleBaselineSamples "HandleCount"
    $workingSetDelta = $last.WorkingSetBytes - $first.WorkingSetBytes
    $privateBytesDelta = $last.PrivateBytes - $first.PrivateBytes
    $threadDelta = $last.ThreadCount - $first.ThreadCount
    $handleDelta = $last.HandleCount - $first.HandleCount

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

    $firstPrivateWindowAverage =
        ($trendSamples |
            Select-Object -First $windowCount |
            Measure-Object PrivateBytes -Average).Average
    $lastPrivateWindowAverage =
        ($trendSamples |
            Select-Object -Last $windowCount |
            Measure-Object PrivateBytes -Average).Average
    $privateWindowAverageDelta =
        $lastPrivateWindowAverage - $firstPrivateWindowAverage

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

    $sumPrivateY = 0.0
    $sumPrivateXY = 0.0

    foreach($sample in $trendSamples)
    {
        $x = [double]$sample.ElapsedSeconds
        $y = [double]$sample.PrivateBytes
        $sumPrivateY += $y
        $sumPrivateXY += $x * $y
    }

    $privateSlopeBytesPerSecond = 0.0

    if($trendDenominator -ne 0.0)
    {
        $privateSlopeBytesPerSecond =
            ($trendSamples.Count * $sumPrivateXY -
                $sumX * $sumPrivateY) /
            $trendDenominator
    }

    $diagnosticSummary = Select-String `
        -LiteralPath $stdoutPath `
        -Pattern "^GUI_DIAGNOSTIC_SUMMARY" |
        Select-Object -Last 1 -ExpandProperty Line

    $audioDriverName =
        if($UseSystemAudio) { "system default" } else { "dummy" }

    $summary = @"
# MiniAV GUI diagnostic run

- Timestamp: $(Get-Date -Format "yyyy-MM-dd HH:mm:ss K")
- Cycles: $Cycles
- Play interval: $PlayMilliseconds ms
- Idle interval: $IdleMilliseconds ms
- Final settle interval: $SettleMilliseconds ms
- Media: $mediaPath
- Sample interval: $SampleIntervalMilliseconds ms
- SDL audio driver: $audioDriverName
- Process exit code: $exitCode
- Timed out: $timedOut
- Samples: $($samples.Count)
- Elapsed: $([math]::Round($totalElapsed, 3)) seconds
- Average normalized CPU: $([math]::Round($averageCpu, 3))%
- Idle normalized CPU: $(if($null -eq $idleAverageCpu) { "unavailable" } else { "$([math]::Round($idleAverageCpu, 3))%" })
- Playback normalized CPU: $(if($null -eq $playbackAverageCpu) { "unavailable" } else { "$([math]::Round($playbackAverageCpu, 3))%" })
- Stable phase comparison window: $([math]::Round($phaseWindowSeconds, 3)) seconds
- Working Set idle / final settle: $(if($null -eq $idleBaselineWorkingSet -or $null -eq $settleBaselineWorkingSet) { "unavailable" } else { "$([math]::Round($idleBaselineWorkingSet, 3)) / $([math]::Round($settleBaselineWorkingSet, 3)) bytes (delta $([math]::Round($settleBaselineWorkingSet - $idleBaselineWorkingSet, 3)))" })
- Private bytes idle / final settle: $(if($null -eq $idleBaselinePrivateBytes -or $null -eq $settleBaselinePrivateBytes) { "unavailable" } else { "$([math]::Round($idleBaselinePrivateBytes, 3)) / $([math]::Round($settleBaselinePrivateBytes, 3)) bytes (delta $([math]::Round($settleBaselinePrivateBytes - $idleBaselinePrivateBytes, 3)))" })
- Threads idle / final settle: $(if($null -eq $idleBaselineThreads -or $null -eq $settleBaselineThreads) { "unavailable" } else { "$([math]::Round($idleBaselineThreads, 3)) / $([math]::Round($settleBaselineThreads, 3)) (delta $([math]::Round($settleBaselineThreads - $idleBaselineThreads, 3)))" })
- Handles idle / final settle: $(if($null -eq $idleBaselineHandles -or $null -eq $settleBaselineHandles) { "unavailable" } else { "$([math]::Round($idleBaselineHandles, 3)) / $([math]::Round($settleBaselineHandles, 3)) (delta $([math]::Round($settleBaselineHandles - $idleBaselineHandles, 3)))" })
- Peak Working Set: $maxWorkingSet bytes
- Peak private bytes: $maxPrivateBytes bytes
- Peak thread count: $maxThreads
- Peak handle count: $maxHandles
- Working Set first-to-last delta: $workingSetDelta bytes
- Private bytes first-to-last delta: $privateBytesDelta bytes
- Thread count first-to-last delta: $threadDelta
- Handle count first-to-last delta: $handleDelta
- Working Set warmup excluded: $warmupSeconds seconds
- First/last window size: $windowCount samples
- First-to-last window average delta: $([math]::Round($windowAverageDelta, 3)) bytes
- Working Set linear slope after warmup: $([math]::Round($workingSetSlopeBytesPerSecond, 3)) bytes/second
- Private bytes first-to-last window average delta: $([math]::Round($privateWindowAverageDelta, 3)) bytes
- Private bytes linear slope after warmup: $([math]::Round($privateSlopeBytesPerSecond, 3)) bytes/second
- GUI summary: $diagnosticSummary
"@

    Set-Content -LiteralPath $summaryPath -Value $summary -Encoding utf8

    if($timedOut)
    {
        throw "GUI diagnostics timed out after $TimeoutSeconds seconds"
    }

    if($exitCode -ne 0)
    {
        throw "GUI diagnostics failed with exit code $exitCode. See $stderrPath"
    }

    if(-not $diagnosticSummary)
    {
        throw "GUI diagnostics did not emit a summary"
    }

    if($Cycles -gt 0)
    {
        $volumeMatch = [regex]::Match(
            $diagnosticSummary,
            "(?:^|\s)volumeUpdates=(\d+)(?:\s|$)")

        if(-not $volumeMatch.Success -or
           [int64]$volumeMatch.Groups[1].Value -le 0)
        {
            throw "GUI diagnostics did not exercise runtime volume updates"
        }
    }

    Write-Output "GUI diagnostics written to $outputPath"
}
finally
{
    if($process -and -not $process.HasExited)
    {
        $process.Kill()
        $process.WaitForExit()
    }

    $env:SDL_AUDIODRIVER = $originalAudioDriver
}
