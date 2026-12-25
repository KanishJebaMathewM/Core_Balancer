param(
    [ValidateSet("system", "process", "decision", "all")]
    [string]$Mode = "all",
    [ValidateRange(1,1000)]
    [int]$Samples = 35,
    [ValidateRange(1,10)]
    [int]$Repeats = 3,
    [switch]$IncludeOneThousand
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$executable = Join-Path $root "build\corebalancer.exe"
$outputDirectory = Join-Path $root "private\benchmarks"
New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null

if (-not (Test-Path $executable)) {
    throw "CoreBalancer executable not found: $executable"
}

$windows = Get-CimInstance -ClassName Win32_OperatingSystem
$cpu = Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1
$config = [ordered]@{
    timestamp = (Get-Date).ToUniversalTime().ToString("o")
    mode = $Mode
    samples = $Samples
    repeats = $Repeats
    executable = $executable
    windows_caption = $windows.Caption
    windows_version = $windows.Version
    architecture = $windows.OSArchitecture
    cpu = $cpu.Name
    logical_processors = [Environment]::ProcessorCount
}
$configPath = Join-Path $outputDirectory "phase4h-benchmark-config.json"
$config | ConvertTo-Json -Depth 4 | Set-Content -Path $configPath -Encoding UTF8

$modes = if ($Mode -eq "all") {
    @("system", "process", "decision")
} else {
    @($Mode)
}

$counts = @($Samples)
if ($IncludeOneThousand) { $counts += 1000 }

$results = @()
foreach ($sampleCount in $counts) {
    foreach ($modeName in $modes) {
        for ($repeat = 1; $repeat -le $Repeats; $repeat++) {
            $arguments = @("--samples", "$sampleCount", "--diagnostics")
            if ($modeName -ne "system") {
                $arguments += @("--processes", "--top", "10", "--sort", "cpu")
            }
            if ($modeName -eq "decision") {
                $arguments += @("--analyze", "--recommend")
            }

            $log = Join-Path $outputDirectory ("phase4h-{0}-{1}-r{2}.log" -f $modeName, $sampleCount, $repeat)
            $errorLog = Join-Path $outputDirectory ("phase4h-{0}-{1}-r{2}.err" -f $modeName, $sampleCount, $repeat)
            $process = Start-Process -FilePath $executable -ArgumentList $arguments `
                -PassThru -RedirectStandardOutput $log -RedirectStandardError $errorLog
            $stopwatch = [Diagnostics.Stopwatch]::StartNew()
            $peakWorkingSet = 0
            $peakPrivateMemory = 0
            $peakHandles = 0
            $peakThreads = 0
            $processCpu = [TimeSpan]::Zero

            while (-not $process.HasExited) {
                try {
                    $observed = Get-Process -Id $process.Id -ErrorAction Stop
                    $processCpu = $observed.TotalProcessorTime
                    $peakWorkingSet = [Math]::Max($peakWorkingSet, $observed.WorkingSet64)
                    $peakPrivateMemory = [Math]::Max($peakPrivateMemory, $observed.PrivateMemorySize64)
                    $peakHandles = [Math]::Max($peakHandles, $observed.HandleCount)
                    $peakThreads = [Math]::Max($peakThreads, $observed.Threads.Count)
                } catch {
                }
                Start-Sleep -Milliseconds 50
            }
            $process.WaitForExit()
            $process.Refresh()
            $stopwatch.Stop()

            $logText = Get-Content -LiteralPath $log -Raw
            $cycleMatch = [regex]::Match(
                $logText,
                "Total observation cycle \| median ([0-9.]+) ms \| P95 ([0-9.]+) ms \| P99 ([0-9.]+) ms \| max ([0-9.]+) ms"
            )
            $intervalMatches = [regex]::Matches($logText, "interval ([0-9.]+) s")
            $intervals = @($intervalMatches | ForEach-Object { [double]$_.Groups[1].Value })
            $sortedIntervals = $intervals | Sort-Object
            $medianInterval = if ($sortedIntervals.Count) {
                $sortedIntervals[[Math]::Floor(($sortedIntervals.Count - 1) / 2)]
            } else { $null }

            $cpuPercent = if ($stopwatch.ElapsedMilliseconds -gt 0) {
                [Math]::Round(
                    $processCpu.TotalMilliseconds / $stopwatch.ElapsedMilliseconds /
                    [Environment]::ProcessorCount * 100,
                    3
                )
            } else { $null }

            $results += [PSCustomObject]@{
                timestamp = (Get-Date).ToUniversalTime().ToString("o")
                mode = $modeName
                samples = $sampleCount
                repeat = $repeat
                elapsed_ms = [Math]::Round($stopwatch.ElapsedMilliseconds, 3)
                cpu_percent_of_host_capacity = $cpuPercent
                peak_working_set_mib = [Math]::Round($peakWorkingSet / 1MB, 3)
                peak_private_memory_mib = [Math]::Round($peakPrivateMemory / 1MB, 3)
                peak_handles = $peakHandles
                peak_threads = $peakThreads
                exit_code = $process.ExitCode
                stderr_bytes = (Get-Item $errorLog).Length
                interval_median_seconds = $medianInterval
                cycle_median_ms = if ($cycleMatch.Success) { [double]$cycleMatch.Groups[1].Value } else { $null }
                cycle_p95_ms = if ($cycleMatch.Success) { [double]$cycleMatch.Groups[2].Value } else { $null }
                cycle_p99_ms = if ($cycleMatch.Success) { [double]$cycleMatch.Groups[3].Value } else { $null }
                cycle_max_ms = if ($cycleMatch.Success) { [double]$cycleMatch.Groups[4].Value } else { $null }
            }
        }
    }
}

$csvPath = Join-Path $outputDirectory "phase4h-benchmark-results.csv"
$results | Export-Csv -LiteralPath $csvPath -NoTypeInformation -Encoding UTF8
$results | ConvertTo-Json -Depth 5
