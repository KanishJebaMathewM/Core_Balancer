param(
    [string]$BuildDirectory = "build\cmake-release",
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$OutputDirectory = "",
    [ValidateRange(1, 20)]
    [int]$Repeats = 5,
    [ValidateRange(500, 5000)]
    [int]$WarmupMilliseconds = 1000,
    [ValidateRange(500, 20000)]
    [int]$PhaseMilliseconds = 2500,
    [ValidateRange(0, 5000)]
    [int]$CooldownMilliseconds = 1000,
    [switch]$PilotOnly,
    [switch]$SkipPilot
)

$ErrorActionPreference = "Stop"
if ($PilotOnly -and $SkipPilot) {
    throw "Choose at most one of -PilotOnly or -SkipPilot."
}

$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root $BuildDirectory
$experiment = Join-Path $build "corebalancer_phase4r3_experiment.exe"
$watchdog = Join-Path $build "corebalancer_test_recovery_watchdog.exe"
$monitor = Join-Path $build "corebalancer.exe"
foreach ($required in @($experiment, $watchdog, $monitor)) {
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
        throw "Required executable not found: $required"
    }
}

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $stamp = (Get-Date).ToUniversalTime().ToString("yyyyMMddTHHmmssZ")
    $OutputDirectory = Join-Path $root ("private\benchmarks\phase4r3-" + $stamp)
} elseif (-not [IO.Path]::IsPathRooted($OutputDirectory)) {
    $OutputDirectory = Join-Path $root $OutputDirectory
}
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$os = Get-CimInstance -ClassName Win32_OperatingSystem
$cpu = Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1
$metadata = [ordered]@{
    started_utc = (Get-Date).ToUniversalTime().ToString("o")
    windows_version = $os.Version
    windows_caption = $os.Caption
    architecture = $os.OSArchitecture
    processor_description = $cpu.Name
    logical_processors = [Environment]::ProcessorCount
    compiler = (& g++ --version | Select-Object -First 1)
    build_configuration = $Configuration
    warmup_ms = $WarmupMilliseconds
    phase_ms = $PhaseMilliseconds
    cooldown_ms = $CooldownMilliseconds
    repetitions = $Repeats
    profile = "same-processor owned latency-sensitive and deterministic CPU workers"
}
$metadata | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $OutputDirectory "host-metadata.json") -Encoding UTF8

$summaryPath = Join-Path $OutputDirectory "run-summary.csv"
$runNumber = 0
$results = [System.Collections.Generic.List[object]]::new()

function Invoke-ExperimentSet {
    param([int]$Count, [string]$SetName)

    foreach ($contention in @("low", "sustained", "bursty")) {
        for ($rep = 1; $rep -le $Count; $rep++) {
            $order = @("A", "B", "C") | Sort-Object { Get-Random }
            foreach ($configuration in $order) {
                $script:runNumber++
                $stem = "{0}-{1}-r{2}-order{3}-{4}" -f $SetName, $contention, $rep, $script:runNumber, $configuration
                $rawPath = Join-Path $OutputDirectory ($stem + ".csv")
                $stdoutPath = Join-Path $OutputDirectory ($stem + ".out")
                $stderrPath = Join-Path $OutputDirectory ($stem + ".err")
                $monitorPath = Join-Path $OutputDirectory ($stem + "-monitor.out")
                $monitorErrorPath = Join-Path $OutputDirectory ($stem + "-monitor.err")
                $monitorProcess = $null
                $monitorOutputTask = $null
                $monitorErrorTask = $null

                if ($configuration -ne "A") {
                    $monitorStart = New-Object System.Diagnostics.ProcessStartInfo
                    $monitorStart.FileName = $monitor
                    $monitorStart.Arguments = "--samples 7 --processes --analyze --recommend"
                    $monitorStart.UseShellExecute = $false
                    $monitorStart.CreateNoWindow = $true
                    $monitorStart.RedirectStandardOutput = $true
                    $monitorStart.RedirectStandardError = $true
                    $monitorProcess = New-Object System.Diagnostics.Process
                    $monitorProcess.StartInfo = $monitorStart
                    if (-not $monitorProcess.Start()) { throw "Could not start the live monitor process." }
                    $monitorOutputTask = $monitorProcess.StandardOutput.ReadToEndAsync()
                    $monitorErrorTask = $monitorProcess.StandardError.ReadToEndAsync()
                    Start-Sleep -Milliseconds 250
                    $monitorProcess.Refresh()
                    if ($monitorProcess.HasExited) {
                        $monitorFailure = $monitorErrorTask.Result
                        Set-Content -LiteralPath $monitorPath -Value $monitorOutputTask.Result -Encoding UTF8
                        Set-Content -LiteralPath $monitorErrorPath -Value $monitorFailure -Encoding UTF8
                        throw "Live monitor failed before the experiment (exit $($monitorProcess.ExitCode)): $monitorFailure"
                    }
                }

                $arguments = @(
                    "--run", $configuration, $contention, ('"{0}"' -f $rawPath), ('"{0}"' -f $watchdog),
                    "$WarmupMilliseconds", "$PhaseMilliseconds", "$CooldownMilliseconds"
                )
                if ($monitorProcess) { $arguments += "$($monitorProcess.Id)" }
                $bench = Start-Process -FilePath $experiment -ArgumentList $arguments `
                    -PassThru -Wait -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
                $bench.Refresh()
                if ($bench.ExitCode -ne 0) {
                    $failure = Get-Content -LiteralPath $stderrPath -Raw
                    if ($monitorProcess -and -not $monitorProcess.HasExited) {
                        Stop-Process -Id $monitorProcess.Id
                        if (-not $monitorProcess.WaitForExit(5000)) {
                            throw "Could not verify shutdown of the monitor process PID $($monitorProcess.Id)."
                        }
                    }
                    if ($monitorProcess) {
                        Set-Content -LiteralPath $monitorPath -Value $monitorOutputTask.Result -Encoding UTF8
                        Set-Content -LiteralPath $monitorErrorPath -Value $monitorErrorTask.Result -Encoding UTF8
                    }
                    throw "Experiment failed (exit $($bench.ExitCode)): $failure"
                }

                $monitorStatus = "not-run (default scheduling)"
                $recommendation = "not-applicable"
                if ($monitorProcess) {
                    $monitorProcess.Refresh()
                    if (-not $monitorProcess.HasExited) {
                        if (-not $monitorProcess.WaitForExit(20000)) {
                            Stop-Process -Id $monitorProcess.Id
                            if (-not $monitorProcess.WaitForExit(5000)) {
                                throw "Could not verify shutdown of the monitor process PID $($monitorProcess.Id)."
                            }
                            $monitorStatus = "timed-out (bounded at 20 s)"
                        }
                    }
                    Set-Content -LiteralPath $monitorPath -Value $monitorOutputTask.Result -Encoding UTF8
                    Set-Content -LiteralPath $monitorErrorPath -Value $monitorErrorTask.Result -Encoding UTF8
                    if ($monitorProcess.HasExited) {
                        $monitorProcess.Refresh()
                        if ($monitorStatus -ne "timed-out (bounded at 20 s)") {
                            $monitorStatus = "exit-$($monitorProcess.ExitCode)"
                        }
                        $monitorText = $monitorOutputTask.Result
                        if ($monitorText -match "(?im)^\s*(Recommendation|Consider below-normal priority)") {
                            $recommendation = "reported; inspect monitor output"
                        } else {
                            $recommendation = "none observed in short live sample"
                        }
                    }
                    $monitorProcess.Dispose()
                }
                $journalLeaks = @(Get-ChildItem -LiteralPath $OutputDirectory -Filter "phase4r3-journal-*.bin" -File)
                if ($journalLeaks.Count -ne 0) {
                    throw "Temporary journal cleanup was not verified: $($journalLeaks.Name -join ', ')"
                }

                $rows = Import-Csv -LiteralPath $rawPath
                $phase = $rows | Where-Object { $_.record_type -eq "summary" -and $_.phase -eq "intervention" } |
                    Select-Object -First 1
                if (-not $phase) { throw "No intervention summary row found in $rawPath" }
                $results.Add([PSCustomObject]@{
                    set = $SetName
                    contention = $contention
                    repetition = $rep
                    randomized_order = ($order -join "")
                    order_index = $script:runNumber
                    configuration = $configuration
                    policy_recommendation = $recommendation
                    monitoring_exit = $monitorStatus
                    intervention_samples = $phase.sample
                    p50_completion_ms = $phase.completion_p50_ms
                    p95_completion_ms = $phase.completion_p95_ms
                    p99_completion_ms = $phase.completion_p99_ms
                    max_completion_ms = $phase.completion_max_ms
                    completion_deadline_miss_rate = $phase.completion_deadline_miss_rate
                    p50_wake_ms = $phase.wake_p50_ms
                    p95_wake_ms = $phase.wake_p95_ms
                    p99_wake_ms = $phase.wake_p99_ms
                    max_wake_ms = $phase.wake_max_ms
                    wake_deadline_miss_rate = $phase.wake_deadline_miss_rate
                    background_units_per_second = $phase.throughput_units_per_second
                    monitoring_cpu_overhead_percent = $phase.cpu_overhead_percent
                    worker_cpu_percent = $phase.worker_cpu_percent
                    worker_working_set_bytes = $phase.working_set_bytes
                    worker_private_bytes = $phase.private_bytes
                    worker_handles = $phase.handles
                    worker_threads = $phase.threads
                    monitor_cpu_ms = $phase.monitor_cpu_ms
                    watchdog_cpu_ms = $phase.watchdog_cpu_ms
                    priority_authorized = $phase.priority_authorized
                    priority_applied = $phase.priority_applied
                    priority_restored = $phase.priority_restored
                    evaluation = $phase.evaluation
                    evaluation_benefit_percent = $phase.estimated_latency_benefit_percent
                    throughput_cost_percent = $phase.background_throughput_cost_percent
                    evaluation_confidence = $phase.evaluation_confidence
                    raw_file = [IO.Path]::GetFileName($rawPath)
                })
                $results | Export-Csv -LiteralPath $summaryPath -NoTypeInformation -Encoding UTF8
                Write-Host ("{0} {1} {2} {3}: {4}; applied={5}; restored={6}" -f `
                    $SetName, $contention, $rep, $configuration, $phase.evaluation,
                    $phase.priority_applied, $phase.priority_restored)
            }
        }
    }
}

if (-not $SkipPilot) {
    Invoke-ExperimentSet -Count 1 -SetName "pilot"
}
if (-not $PilotOnly) {
    Invoke-ExperimentSet -Count $Repeats -SetName "repeated"
}

$metadata.finished_utc = (Get-Date).ToUniversalTime().ToString("o")
$metadata | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $OutputDirectory "host-metadata.json") -Encoding UTF8
Write-Host "Raw runs and run summary saved in: $OutputDirectory"
