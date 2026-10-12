param(
    [string]$BuildDir = "build-windows-ucrt64",
    [string]$Executable = "",
    [ValidateRange(0, 2147483647)]
    [int]$TargetProcessId = 0,
    [ValidateRange(1, 1440)]
    [int]$DurationMinutes = 20,
    [ValidateRange(100, 60000)]
    [int]$SampleIntervalMilliseconds = 1000,
    [string]$OutputDir = "",
    [string]$ObservationNotes = "",
    [switch]$CloseAtEnd,
    [ValidateRange(1, 120)]
    [int]$CloseTimeoutSeconds = 10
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
        [object[]]$Samples,
        [string]$PropertyName,
        [double]$WarmupSeconds,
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
        [math]::Max([int](60000 / $SampleIntervalMilliseconds), 1),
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

if([string]::IsNullOrWhiteSpace($Executable))
{
    $buildPath = Resolve-RepositoryPath -Path $BuildDir -RepositoryRoot $repositoryRoot
    $executablePath = Join-Path $buildPath "miniav_gui_prototype.exe"
}
else
{
    $executablePath = Resolve-RepositoryPath -Path $Executable -RepositoryRoot $repositoryRoot
}

if($TargetProcessId -eq 0 -and
   -not (Test-Path -LiteralPath $executablePath -PathType Leaf))
{
    throw "GUI executable not found: $executablePath"
}

if([string]::IsNullOrWhiteSpace($OutputDir))
{
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $OutputDir = Join-Path $repositoryRoot "artifacts/diagnostics/$stamp-gui"
}

$outputPath = Resolve-RepositoryPath -Path $OutputDir -RepositoryRoot $repositoryRoot
New-Item -ItemType Directory -Force -Path $outputPath | Out-Null

$csvPath = Join-Path $outputPath "gui-process-samples.csv"
$summaryJsonPath = Join-Path $outputPath "summary.json"
$summaryMarkdownPath = Join-Path $outputPath "summary.md"

$launchedByScript = $TargetProcessId -eq 0

if($launchedByScript)
{
    $process = Start-Process -FilePath $executablePath -PassThru
}
else
{
    $process = Get-Process -Id $TargetProcessId -ErrorAction Stop
    $executablePath = $process.Path
}

$samples = [System.Collections.Generic.List[object]]::new()
$logicalProcessors = [Environment]::ProcessorCount
$startedAt = Get-Date
$deadline = $startedAt.AddMinutes($DurationMinutes)
$previousSampleTime = $startedAt
$previousCpuSeconds = 0.0
$exitedDuringSampling = $false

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
    $exitedDuringSampling = $true
}

while(-not $exitedDuringSampling -and (Get-Date) -lt $deadline)
{
    $remainingMilliseconds = [int][math]::Max(
        1,
        [math]::Min(
            $SampleIntervalMilliseconds,
            ($deadline - (Get-Date)).TotalMilliseconds))

    if($process.WaitForExit($remainingMilliseconds))
    {
        $exitedDuringSampling = $true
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
        $exitedDuringSampling = $true
    }
}

$samplingFinishedAt = Get-Date
$samplingElapsedSeconds = ($samplingFinishedAt - $startedAt).TotalSeconds
$requiredSeconds = $DurationMinutes * 60.0
$durationRequirementMet =
    -not $exitedDuringSampling -and
    $samplingElapsedSeconds -ge ($requiredSeconds - $SampleIntervalMilliseconds / 1000.0)

$closeRequested = $false
$closeRequestAccepted = $false
$closeCompleted = $false
$closeElapsedSeconds = $null

if($CloseAtEnd -and -not $process.HasExited)
{
    $closeRequested = $true
    $closeStartedAt = Get-Date
    $closeRequestAccepted = $process.CloseMainWindow()

    if($closeRequestAccepted)
    {
        $closeCompleted = $process.WaitForExit($CloseTimeoutSeconds * 1000)
    }

    $closeElapsedSeconds = [math]::Round(((Get-Date) - $closeStartedAt).TotalSeconds, 3)
}

$processExited = $process.HasExited
$exitCode = $null

if($processExited)
{
    $process.WaitForExit()
    $exitCode = $process.ExitCode
}

$sampleArray = @($samples)
$samples | Export-Csv -LiteralPath $csvPath -NoTypeInformation -Encoding utf8
$warmupSeconds = if($samplingElapsedSeconds -ge 120.0) { 60.0 } else { 0.0 }
$workingSetTrend = Get-MetricTrend $sampleArray "WorkingSetBytes" $warmupSeconds $SampleIntervalMilliseconds
$privateBytesTrend = Get-MetricTrend $sampleArray "PrivateBytes" $warmupSeconds $SampleIntervalMilliseconds
$threadTrend = Get-MetricTrend $sampleArray "ThreadCount" $warmupSeconds $SampleIntervalMilliseconds
$handleTrend = Get-MetricTrend $sampleArray "HandleCount" $warmupSeconds $SampleIntervalMilliseconds
$averageCpu = $null

if($sampleArray.Count -gt 0)
{
    $averageCpu = [math]::Round(
        [double](($sampleArray |
            Measure-Object CpuPercentNormalized -Average).Average),
        3)
}

$status =
    if(-not $durationRequirementMet) {
        "incomplete-duration"
    } elseif($CloseAtEnd -and -not $closeCompleted) {
        "sampling-complete-close-incomplete"
    } else {
        "sampling-complete"
    }

$summaryObject = [ordered]@{
    schemaVersion = 1
    runKind = "real-gui-process-resource-diagnostic"
    status = $status
    startedAt = $startedAt.ToString("o")
    samplingFinishedAt = $samplingFinishedAt.ToString("o")
    executable = $executablePath
    processId = $process.Id
    launchedByScript = $launchedByScript
    requestedDurationMinutes = $DurationMinutes
    samplingElapsedSeconds = [math]::Round($samplingElapsedSeconds, 3)
    durationRequirementMet = $durationRequirementMet
    sampleIntervalMilliseconds = $SampleIntervalMilliseconds
    sampleCount = $sampleArray.Count
    averageNormalizedCpuPercent = $averageCpu
    warmupExcludedSeconds = $warmupSeconds
    processExited = $processExited
    processExitCode = $exitCode
    closeRequested = $closeRequested
    closeRequestAccepted = $closeRequestAccepted
    closeCompletedWithinTimeout = $closeCompleted
    closeElapsedSeconds = $closeElapsedSeconds
    observationNotes = $ObservationNotes
    trends = [ordered]@{
        workingSetBytes = $workingSetTrend
        privateBytes = $privateBytesTrend
        threadCount = $threadTrend
        handleCount = $handleTrend
    }
    limitations = @(
        "The sampler verifies the real GUI process and elapsed duration, but cannot prove which interactive playback actions were performed.",
        "Pipeline queue peaks and internal join metrics come from the separate headless runner; this process sampler records OS counters and optional graceful-close latency."
    )
}

$summaryObject |
    ConvertTo-Json -Depth 8 |
    Set-Content -LiteralPath $summaryJsonPath -Encoding utf8

$summaryMarkdown = @"
# MiniAV real GUI resource diagnostic

- Status: $status
- Executable: $executablePath
- Process ID: $($process.Id)
- Launched by sampler: $launchedByScript
- Requested duration: $DurationMinutes minutes
- Sampled duration: $([math]::Round($samplingElapsedSeconds, 3)) seconds
- Duration requirement met: $durationRequirementMet
- Samples: $($sampleArray.Count)
- Average normalized CPU: $(Format-DiagnosticValue $averageCpu)%
- Process exited: $processExited
- Exit code: $(Format-DiagnosticValue $exitCode)
- Graceful close requested / accepted / completed: $closeRequested / $closeRequestAccepted / $closeCompleted
- Graceful close elapsed: $(Format-DiagnosticValue $closeElapsedSeconds) seconds
- Observation notes: $(if([string]::IsNullOrWhiteSpace($ObservationNotes)) { "none supplied" } else { $ObservationNotes })

## Resource trends after warmup

| Metric | First | Last | Endpoint delta | Peak | First/last one-minute window delta | Linear slope per second |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Working Set bytes | $(Format-DiagnosticValue $workingSetTrend.First) | $(Format-DiagnosticValue $workingSetTrend.Last) | $(Format-DiagnosticValue $workingSetTrend.FirstLastDelta) | $(Format-DiagnosticValue $workingSetTrend.Maximum) | $(Format-DiagnosticValue $workingSetTrend.WindowAverageDelta) | $(Format-DiagnosticValue $workingSetTrend.SlopePerSecond) |
| Private bytes | $(Format-DiagnosticValue $privateBytesTrend.First) | $(Format-DiagnosticValue $privateBytesTrend.Last) | $(Format-DiagnosticValue $privateBytesTrend.FirstLastDelta) | $(Format-DiagnosticValue $privateBytesTrend.Maximum) | $(Format-DiagnosticValue $privateBytesTrend.WindowAverageDelta) | $(Format-DiagnosticValue $privateBytesTrend.SlopePerSecond) |
| Threads | $(Format-DiagnosticValue $threadTrend.First) | $(Format-DiagnosticValue $threadTrend.Last) | $(Format-DiagnosticValue $threadTrend.FirstLastDelta) | $(Format-DiagnosticValue $threadTrend.Maximum) | $(Format-DiagnosticValue $threadTrend.WindowAverageDelta) | $(Format-DiagnosticValue $threadTrend.SlopePerSecond) |
| Handles | $(Format-DiagnosticValue $handleTrend.First) | $(Format-DiagnosticValue $handleTrend.Last) | $(Format-DiagnosticValue $handleTrend.FirstLastDelta) | $(Format-DiagnosticValue $handleTrend.Maximum) | $(Format-DiagnosticValue $handleTrend.WindowAverageDelta) | $(Format-DiagnosticValue $handleTrend.SlopePerSecond) |

This sampler measures the real MiniAV GUI process. Record the Open, playback, Seek, Stop, reopen, and idle actions performed in ObservationNotes so the result is reviewable. It does not infer those actions from process counters.
"@

Set-Content -LiteralPath $summaryMarkdownPath -Value $summaryMarkdown -Encoding utf8
Write-Output "GUI resource diagnostics written to $outputPath"

if(-not $durationRequirementMet)
{
    throw "The GUI process exited before the requested sampling duration. See $summaryJsonPath"
}

if($CloseAtEnd -and -not $closeCompleted)
{
    throw "GUI sampling completed, but graceful close did not complete within the timeout. See $summaryJsonPath"
}
