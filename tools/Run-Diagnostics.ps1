param(
    [string]$BuildDir = "build-windows-ucrt64",
    [string]$Media = "samples/BeatTest.mp4",
    [string]$SecondaryMedia = "samples/BeatTest.mp4",
    [ValidateRange(1, 10000)]
    [int]$Iterations = 30,
    [ValidateSet("eof", "stop", "pause-stop", "seek-stop", "reopen")]
    [string]$Scenario = "reopen",
    [ValidateRange(1, 60000)]
    [int]$SessionHoldMilliseconds = 100,
    [ValidateRange(50, 60000)]
    [int]$SampleIntervalMilliseconds = 100,
    [ValidateRange(30, 7200)]
    [int]$TimeoutSeconds = 900,
    [string]$OutputDir = "",
    [switch]$UseSystemAudio
)

$ErrorActionPreference = "Stop"

function Resolve-RepositoryPath
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$RepositoryRoot
    )

    if([System.IO.Path]::IsPathRooted($Path))
    {
        return [System.IO.Path]::GetFullPath($Path)
    }

    return [System.IO.Path]::GetFullPath((Join-Path $RepositoryRoot $Path))
}

function Get-MetricTrend
{
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyCollection()]
        [object[]]$Samples,
        [Parameter(Mandatory = $true)]
        [string]$PropertyName,
        [Parameter(Mandatory = $true)]
        [double]$WarmupSeconds,
        [Parameter(Mandatory = $true)]
        [int]$SampleIntervalMilliseconds
    )

    $trendSamples = @(
        $Samples | Where-Object {
            [double]$_.ElapsedSeconds -ge $WarmupSeconds
        })

    if($trendSamples.Count -eq 0)
    {
        return [pscustomobject]@{
            Property = $PropertyName
            Samples = 0
            First = $null
            Last = $null
            FirstLastDelta = $null
            Minimum = $null
            Maximum = $null
            Average = $null
            FirstWindowAverage = $null
            LastWindowAverage = $null
            WindowAverageDelta = $null
            SlopePerSecond = $null
        }
    }

    $windowCount = [math]::Min(
        [math]::Max([int](5000 / $SampleIntervalMilliseconds), 1),
        [math]::Max([int]($trendSamples.Count / 3), 1))

    $firstWindowAverage =
        ($trendSamples |
            Select-Object -First $windowCount |
            Measure-Object -Property $PropertyName -Average).Average
    $lastWindowAverage =
        ($trendSamples |
            Select-Object -Last $windowCount |
            Measure-Object -Property $PropertyName -Average).Average

    $sumX = 0.0
    $sumY = 0.0
    $sumXY = 0.0
    $sumX2 = 0.0

    foreach($sample in $trendSamples)
    {
        $x = [double]$sample.ElapsedSeconds
        $y = [double]$sample.$PropertyName
        $sumX += $x
        $sumY += $y
        $sumXY += $x * $y
        $sumX2 += $x * $x
    }

    $denominator = $trendSamples.Count * $sumX2 - $sumX * $sumX
    $slopePerSecond = 0.0

    if($denominator -ne 0.0)
    {
        $slopePerSecond =
            ($trendSamples.Count * $sumXY - $sumX * $sumY) / $denominator
    }

    $measure = $trendSamples | Measure-Object -Property $PropertyName -Minimum -Maximum -Average

    return [pscustomobject]@{
        Property = $PropertyName
        Samples = $trendSamples.Count
        First = [double]$trendSamples[0].$PropertyName
        Last = [double]$trendSamples[$trendSamples.Count - 1].$PropertyName
        FirstLastDelta = [double]$trendSamples[$trendSamples.Count - 1].$PropertyName -
            [double]$trendSamples[0].$PropertyName
        Minimum = [double]$measure.Minimum
        Maximum = [double]$measure.Maximum
        Average = [math]::Round([double]$measure.Average, 3)
        FirstWindowAverage = [math]::Round([double]$firstWindowAverage, 3)
        LastWindowAverage = [math]::Round([double]$lastWindowAverage, 3)
        WindowAverageDelta =
            [math]::Round([double]($lastWindowAverage - $firstWindowAverage), 3)
        SlopePerSecond = [math]::Round($slopePerSecond, 3)
    }
}

function Format-DiagnosticValue
{
    param([object]$Value)

    if($null -eq $Value)
    {
        return "unavailable"
    }

    return [string]$Value
}

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$buildPath = Resolve-RepositoryPath -Path $BuildDir -RepositoryRoot $repositoryRoot
$mediaPath = Resolve-RepositoryPath -Path $Media -RepositoryRoot $repositoryRoot
$secondaryMediaPath =
    Resolve-RepositoryPath -Path $SecondaryMedia -RepositoryRoot $repositoryRoot
$executable = Join-Path $buildPath "miniav_stability.exe"

if(-not (Test-Path -LiteralPath $executable -PathType Leaf))
{
    throw "Diagnostic executable not found: $executable"
}

if(-not (Test-Path -LiteralPath $mediaPath -PathType Leaf))
{
    throw "Media file not found: $mediaPath"
}

if($Scenario -eq "reopen" -and
   -not (Test-Path -LiteralPath $secondaryMediaPath -PathType Leaf))
{
    throw "Secondary media file not found: $secondaryMediaPath"
}

if([string]::IsNullOrWhiteSpace($OutputDir))
{
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutputDir = Join-Path $repositoryRoot "artifacts/diagnostics/$stamp-$Scenario"
}

$outputPath = Resolve-RepositoryPath -Path $OutputDir -RepositoryRoot $repositoryRoot
New-Item -ItemType Directory -Force -Path $outputPath | Out-Null

$stdoutPath = Join-Path $outputPath "runner.stdout.log"
$stderrPath = Join-Path $outputPath "runner.stderr.log"
$processCsvPath = Join-Path $outputPath "process-samples.csv"
$sessionCsvPath = Join-Path $outputPath "session-metrics.csv"
$eventsJsonlPath = Join-Path $outputPath "runner-events.jsonl"
$summaryJsonPath = Join-Path $outputPath "summary.json"
$summaryMarkdownPath = Join-Path $outputPath "summary.md"

$originalAudioDriver = $env:SDL_AUDIODRIVER

$process = $null

if(-not $UseSystemAudio)
{
    $env:SDL_AUDIODRIVER = "dummy"
}

try
{
    $quotedMedia = '"' + $mediaPath.Replace('"', '\"') + '"'
    $quotedSecondaryMedia = '"' + $secondaryMediaPath.Replace('"', '\"') + '"'
    $runnerArguments = @(
        $quotedMedia,
        [string]$Iterations,
        $Scenario,
        $quotedSecondaryMedia,
        [string]$SessionHoldMilliseconds)

    $process = Start-Process `
        -FilePath $executable `
        -ArgumentList $runnerArguments `
        -RedirectStandardOutput $stdoutPath `
        -RedirectStandardError $stderrPath `
        -NoNewWindow `
        -PassThru

    $samples = [System.Collections.Generic.List[object]]::new()
    $logicalProcessors = [Environment]::ProcessorCount
    $startedAt = Get-Date
    $previousSampleTime = $startedAt
    $previousCpuSeconds = 0.0
    $timedOut = $false

    try
    {
        $process.Refresh()
        $previousCpuSeconds = $process.TotalProcessorTime.TotalSeconds

        if(-not $process.HasExited)
        {
            $samples.Add([pscustomobject]@{
                Timestamp = $startedAt.ToString("o")
                ElapsedSeconds = 0.0
                CpuPercentNormalized = 0.0
                CpuTotalSeconds = [math]::Round($previousCpuSeconds, 3)
                WorkingSetBytes = $process.WorkingSet64
                PrivateBytes = $process.PrivateMemorySize64
                ThreadCount = $process.Threads.Count
                HandleCount = $process.HandleCount
            })
        }
    }
    catch [System.InvalidOperationException]
    {
        # A very short diagnostic may finish before its initial sample.
    }

    while(-not $process.WaitForExit($SampleIntervalMilliseconds))
    {
        if(((Get-Date) - $startedAt).TotalSeconds -ge $TimeoutSeconds)
        {
            $timedOut = $true
            $process.Kill()
            $process.WaitForExit()
            break
        }

        try
        {
            $process.Refresh()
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

    if(-not $process.HasExited)
    {
        $process.WaitForExit()
    }

    $finishedAt = Get-Date
    $exitCode = if($timedOut) { -1 } else { $process.ExitCode }
    $samples | Export-Csv -LiteralPath $processCsvPath -NoTypeInformation -Encoding utf8

    $runnerEventLines = @(
        Select-String -LiteralPath $stdoutPath -Pattern "^DIAGNOSTIC_JSON " |
            ForEach-Object { $_.Line.Substring("DIAGNOSTIC_JSON ".Length) })
    $runnerEvents = @(
        $runnerEventLines | ForEach-Object { $_ | ConvertFrom-Json })

    if($runnerEventLines.Count -gt 0)
    {
        Set-Content -LiteralPath $eventsJsonlPath -Value $runnerEventLines -Encoding utf8
        $runnerEvents |
            Select-Object cycle, session, phase, scenario, media, elapsedSeconds,
                stopSeconds, totalCurrentQueueBytes, sumQueuePeaksBytes,
                videoPacketPeakBytes, audioPacketPeakBytes, videoFramePeakBytes,
                audioPcmPeakBytes, audioPcmPeakDurationSeconds, videoDroppedFrames,
                videoPeakConsecutiveDrops, videoWaitSeconds, videoWorstLateSeconds,
                maxJoinSeconds, renderedFrames |
            Export-Csv -LiteralPath $sessionCsvPath -NoTypeInformation -Encoding utf8
    }
    else
    {
        New-Item -ItemType File -Force -Path $eventsJsonlPath | Out-Null
        New-Item -ItemType File -Force -Path $sessionCsvPath | Out-Null
    }

    $runnerSummaryMatches = @(
        Select-String -LiteralPath $stdoutPath -Pattern "^DIAGNOSTIC_SUMMARY_JSON ")
    $runnerSummary = $null

    if($runnerSummaryMatches.Count -gt 0)
    {
        $runnerSummaryLine = $runnerSummaryMatches[$runnerSummaryMatches.Count - 1].Line
        $runnerSummary =
            $runnerSummaryLine.Substring("DIAGNOSTIC_SUMMARY_JSON ".Length) |
            ConvertFrom-Json
    }

    $totalElapsedSeconds = ($finishedAt - $startedAt).TotalSeconds
    $warmupSeconds =
        if($totalElapsedSeconds -ge 120.0) {
            60.0
        } elseif($totalElapsedSeconds -ge 5.0) {
            [math]::Round([math]::Min(5.0, $totalElapsedSeconds * 0.2), 3)
        } else {
            0.0
        }
    $sampleArray = @($samples)
    $workingSetTrend = Get-MetricTrend `
        -Samples $sampleArray `
        -PropertyName "WorkingSetBytes" `
        -WarmupSeconds $warmupSeconds `
        -SampleIntervalMilliseconds $SampleIntervalMilliseconds
    $privateBytesTrend = Get-MetricTrend `
        -Samples $sampleArray `
        -PropertyName "PrivateBytes" `
        -WarmupSeconds $warmupSeconds `
        -SampleIntervalMilliseconds $SampleIntervalMilliseconds
    $threadTrend = Get-MetricTrend `
        -Samples $sampleArray `
        -PropertyName "ThreadCount" `
        -WarmupSeconds $warmupSeconds `
        -SampleIntervalMilliseconds $SampleIntervalMilliseconds
    $handleTrend = Get-MetricTrend `
        -Samples $sampleArray `
        -PropertyName "HandleCount" `
        -WarmupSeconds $warmupSeconds `
        -SampleIntervalMilliseconds $SampleIntervalMilliseconds

    $averageCpu = $null

    if($sampleArray.Count -gt 0)
    {
        $averageCpu = [math]::Round(
            [double](($sampleArray |
                Measure-Object CpuPercentNormalized -Average).Average),
            3)
    }

    $expectedSessions = if($Scenario -eq "reopen") { $Iterations * 2 } else { $Iterations }
    $sessionCountMatches = $runnerEvents.Count -eq $expectedSessions
    $runnerSummaryMatchesSessions =
        $null -ne $runnerSummary -and
        [int]$runnerSummary.sessions -eq $expectedSessions
    $runSucceeded =
        -not $timedOut -and
        $exitCode -eq 0 -and
        $sessionCountMatches -and
        $runnerSummaryMatchesSessions

    $audioDriverName = if($UseSystemAudio) { "system default" } else { "dummy" }
    $summaryObject = [ordered]@{
        schemaVersion = 1
        runKind = "headless-controller-diagnostic"
        satisfiesRealGuiTwentyMinuteRequirement = $false
        status = if($runSucceeded) { "completed" } else { "failed" }
        sessionExecutionStatus = if($runSucceeded) { "passed" } else { "failed" }
        resourceTrendVerdict = "review-required"
        startedAt = $startedAt.ToString("o")
        finishedAt = $finishedAt.ToString("o")
        elapsedSeconds = [math]::Round($totalElapsedSeconds, 3)
        scenario = $Scenario
        iterations = $Iterations
        expectedSessions = $expectedSessions
        observedSessions = $runnerEvents.Count
        media = $mediaPath
        secondaryMedia = $secondaryMediaPath
        sessionHoldMilliseconds = $SessionHoldMilliseconds
        sampleIntervalMilliseconds = $SampleIntervalMilliseconds
        audioDriver = $audioDriverName
        processExitCode = $exitCode
        timedOut = $timedOut
        timeoutSeconds = $TimeoutSeconds
        sampleCount = $sampleArray.Count
        averageNormalizedCpuPercent = $averageCpu
        warmupExcludedSeconds = $warmupSeconds
        trends = [ordered]@{
            workingSetBytes = $workingSetTrend
            privateBytes = $privateBytesTrend
            threadCount = $threadTrend
            handleCount = $handleTrend
        }
        runner = $runnerSummary
        artifacts = [ordered]@{
            processSamplesCsv = $processCsvPath
            sessionMetricsCsv = $sessionCsvPath
            runnerEventsJsonl = $eventsJsonlPath
            stdoutLog = $stdoutPath
            stderrLog = $stderrPath
        }
        interpretation =
            "Trend values are observations for leak review; this headless run is not a real GUI 20-minute acceptance run."
    }

    $summaryObject |
        ConvertTo-Json -Depth 8 |
        Set-Content -LiteralPath $summaryJsonPath -Encoding utf8

    $maxQueueBytes =
        if($null -ne $runnerSummary) {
            Format-DiagnosticValue $runnerSummary.maxSumQueuePeaksBytes
        } else {
            "unavailable"
        }
    $maxJoinSeconds =
        if($null -ne $runnerSummary) {
            Format-DiagnosticValue $runnerSummary.maxJoinSeconds
        } else {
            "unavailable"
        }
    $maxStopSeconds =
        if($null -ne $runnerSummary) {
            Format-DiagnosticValue $runnerSummary.maxStopSeconds
        } else {
            "unavailable"
        }

    $summaryMarkdown = @"
# MiniAV headless controller diagnostic

- Execution status: $($summaryObject.status)
- Session execution: $($summaryObject.sessionExecutionStatus)
- Resource trend verdict: $($summaryObject.resourceTrendVerdict)
- Timestamp: $($startedAt.ToString("yyyy-MM-dd HH:mm:ss K"))
- Scenario: $Scenario
- Cycles requested: $Iterations
- Sessions expected / observed: $expectedSessions / $($runnerEvents.Count)
- Primary media: $mediaPath
- Secondary media: $secondaryMediaPath
- Session hold: $SessionHoldMilliseconds ms
- Sample interval: $SampleIntervalMilliseconds ms
- SDL audio driver: $audioDriverName
- Process exit code: $exitCode
- Timed out: $timedOut
- Timeout: $TimeoutSeconds seconds
- Process samples: $($sampleArray.Count)
- Trend warmup excluded: $warmupSeconds seconds
- Average normalized CPU: $(Format-DiagnosticValue $averageCpu)%
- Peak sum of per-queue peaks: $maxQueueBytes bytes
- Maximum pipeline join observation: $maxJoinSeconds seconds
- Maximum Controller Stop duration: $maxStopSeconds seconds

## Resource trends

| Metric | First | Last | Endpoint delta | Peak | First/last window delta | Linear slope per second |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Working Set bytes | $(Format-DiagnosticValue $workingSetTrend.First) | $(Format-DiagnosticValue $workingSetTrend.Last) | $(Format-DiagnosticValue $workingSetTrend.FirstLastDelta) | $(Format-DiagnosticValue $workingSetTrend.Maximum) | $(Format-DiagnosticValue $workingSetTrend.WindowAverageDelta) | $(Format-DiagnosticValue $workingSetTrend.SlopePerSecond) |
| Private bytes | $(Format-DiagnosticValue $privateBytesTrend.First) | $(Format-DiagnosticValue $privateBytesTrend.Last) | $(Format-DiagnosticValue $privateBytesTrend.FirstLastDelta) | $(Format-DiagnosticValue $privateBytesTrend.Maximum) | $(Format-DiagnosticValue $privateBytesTrend.WindowAverageDelta) | $(Format-DiagnosticValue $privateBytesTrend.SlopePerSecond) |
| Threads | $(Format-DiagnosticValue $threadTrend.First) | $(Format-DiagnosticValue $threadTrend.Last) | $(Format-DiagnosticValue $threadTrend.FirstLastDelta) | $(Format-DiagnosticValue $threadTrend.Maximum) | $(Format-DiagnosticValue $threadTrend.WindowAverageDelta) | $(Format-DiagnosticValue $threadTrend.SlopePerSecond) |
| Handles | $(Format-DiagnosticValue $handleTrend.First) | $(Format-DiagnosticValue $handleTrend.Last) | $(Format-DiagnosticValue $handleTrend.FirstLastDelta) | $(Format-DiagnosticValue $handleTrend.Maximum) | $(Format-DiagnosticValue $handleTrend.WindowAverageDelta) | $(Format-DiagnosticValue $handleTrend.SlopePerSecond) |

Long runs exclude the first 60 seconds from trend fitting. Short repeated-session runs exclude the first 20%, capped at five seconds, so process startup does not dominate the trend. Queue byte metrics are tracked payload estimates. The sum of queue peaks is the sum of each queue's individual peak and is not a simultaneous global peak.

This report describes a headless Controller and pipeline run. It does not satisfy the separate real GUI 20-minute resource acceptance run, and trend data requires review before drawing a leak conclusion.
"@

    Set-Content -LiteralPath $summaryMarkdownPath -Value $summaryMarkdown -Encoding utf8

    if(-not $runSucceeded)
    {
        throw "Diagnostic run failed or produced an incomplete session record. See $summaryJsonPath"
    }

    Write-Output "Diagnostics written to $outputPath"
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
