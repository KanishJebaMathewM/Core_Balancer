param(
    [string]$BuildDirectory = "build\cmake-release",
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$OutputDirectory = "",
    [ValidateRange(1, 20)]
    [int]$Repeats = 5,
    [ValidateRange(65000, 90000)]
    [int]$WarmupMilliseconds = 70000,
    [ValidateRange(10000, 20000)]
    [int]$PhaseMilliseconds = 16000,
    [ValidateRange(0, 5000)]
    [int]$CooldownMilliseconds = 2000,
    [int]$Seed = 504031,
    [ValidateRange(0, 63)]
    [int]$LogicalProcessor,
    [ValidateSet("low", "sustained", "bursty", "mixed")]
    [string[]]$Profiles = @("low", "sustained"),
    [string]$PilotEvidenceDirectory = "",
    [switch]$PilotOnly,
    [switch]$SkipPilot,
    [switch]$Resume
)

$ErrorActionPreference = "Stop"
if ($PilotOnly -and $SkipPilot) {
    throw "Choose at most one of -PilotOnly or -SkipPilot."
}

if ($Resume -and (-not $SkipPilot -or [string]::IsNullOrWhiteSpace($OutputDirectory))) {
    throw "-Resume requires -SkipPilot and an explicit existing -OutputDirectory."
}

$root = Split-Path -Parent $PSScriptRoot
$build = if ([IO.Path]::IsPathRooted($BuildDirectory)) { $BuildDirectory } else { Join-Path $root $BuildDirectory }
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
    $OutputDirectory = Join-Path $root ("private\benchmarks\phase5a1-" + $stamp)
} elseif (-not [IO.Path]::IsPathRooted($OutputDirectory)) {
    $OutputDirectory = Join-Path $root $OutputDirectory
}
if ($Resume) {
    if (-not (Test-Path -LiteralPath $OutputDirectory -PathType Container)) {
        throw "Campaign directory does not exist: $OutputDirectory"
    }
} else {
    New-Item -ItemType Directory -Path $OutputDirectory | Out-Null
}
$random = [Random]::new($Seed)
$monitorSamples = 3 + [int][Math]::Ceiling(($WarmupMilliseconds + 3 * $PhaseMilliseconds) / 2000.0)

function Get-Shuffled {
    param([string[]]$Values)
    $order = $Values.Clone()
    for ($i = $order.Length - 1; $i -gt 0; $i--) {
        $j = $random.Next($i + 1)
        $order[$i], $order[$j] = $order[$j], $order[$i]
    }
    $order
}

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
    random_seed = $Seed
    profiles = $Profiles
    processor = if ($PSBoundParameters.ContainsKey("LogicalProcessor")) { "$LogicalProcessor" } else { "lowest permitted" }
    monitor_samples = $monitorSamples
    binaries_sha256 = (@($experiment, $watchdog, $monitor) | ForEach-Object {
        (Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash
    }) -join '|'
    profile = "same-processor owned latency-sensitive and deterministic CPU workers"
}
$metadataPath = Join-Path $OutputDirectory "host-metadata.json"
$summaryPath = Join-Path $OutputDirectory "run-summary.csv"
$runNumber = 0
$results = [System.Collections.Generic.List[object]]::new()
$checkpoint = @()
if ($Resume) {
    $previous = Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json
    $checkpoint = @(Import-Csv -LiteralPath $summaryPath)
    if ($checkpoint.Count -eq 0 -or $checkpoint.Count -gt (4 * $Profiles.Count * $Repeats)) {
        throw "Recorded run count does not match the requested campaign."
    }
    foreach ($key in $metadata.Keys) {
        if ($key -ne 'started_utc' -and (($metadata[$key] -join '|') -ne ($previous.$key -join '|'))) {
            throw "Campaign setting or host property changed: $key"
        }
    }
    $metadata.resumed_utc = @($previous.resumed_utc | Where-Object { $_ }) + $metadata.started_utc
    $metadata.started_utc = $previous.started_utc
}

function Assert-PilotQuality {
    param([object[]]$Trials, [string]$Directory)
    $pilot = @($Trials | Where-Object set -eq "pilot")
    if ($pilot.Count -ne 4 * $Profiles.Count -or @($pilot | Where-Object status -ne "completed").Count) {
        throw "Pilot did not complete all A/B/C/D trials."
    }
    foreach ($profile in $Profiles) {
        $profileRuns = @($pilot | Where-Object contention -eq $profile)
        if ($profileRuns.Count -ne 4 -or @($profileRuns.configuration | Sort-Object -Unique).Count -ne 4) {
            throw "Pilot lacks a complete $profile comparison block."
        }
    }
    foreach ($trial in $pilot) {
        $phases = @(Import-Csv -LiteralPath (Join-Path $Directory $trial.raw_file) |
            Where-Object record_type -eq "summary")
        if ($phases.Count -ne 3 -or @($phases | Where-Object {
            $_.comparable_windows -ne "1" -or [double]$_.sample_coverage -lt 0.90
        }).Count) { throw "Pilot trial $($trial.order_index) failed window coverage or duration checks." }

        $baseline = $phases | Where-Object phase -eq "baseline"
        if ([double]$baseline.pressure_history_seconds -lt 60) {
            throw "Pilot trial $($trial.order_index) lacked a full measured pressure history."
        }
        if ($trial.contention -eq "low" -and
            ([double]$baseline.completion_deadline_miss_rate -gt 0.10 -or
            ($trial.configuration -eq "D" -and $trial.priority_applied -ne "no"))) {
            throw "Pilot trial $($trial.order_index) failed low-contention calibration."
        }
        if ($trial.contention -eq "sustained" -and $trial.configuration -eq "D" -and
            ($baseline.baseline_comparable -ne "1" -or [double]$baseline.measured_local_cpu_fraction -lt 0.75 -or
            $trial.priority_applied -ne "yes" -or $trial.priority_restored -ne "yes" -or
            [double]$baseline.live_checkpoint_ms -le 0 -or [int]$baseline.journal_records -lt 3)) {
            throw "Pilot did not verify the sustained native adaptive lifecycle."
        }
        if ($trial.priority_applied -eq "yes" -and
            ($trial.priority_restored -ne "yes" -or [double]$trial.lease_duration_ms -gt ($PhaseMilliseconds + 3000))) {
            throw "Pilot failed bounded priority restoration."
        }
        if ($trial.configuration -eq "D" -and
            $trial.early_evaluation -in @("Harmful", "Inconclusive", "Insufficient evidence", "Neutral") -and
            [double]$trial.lease_duration_ms -ge $PhaseMilliseconds) {
            throw "The adaptive checkpoint rejected continuation without an early restoration."
        }
    }
}

function Invoke-ExperimentSet {
    param([int]$Count, [string]$SetName, [switch]$ValidateOnly)

    for ($rep = 1; $rep -le $Count; $rep++) {
        foreach ($contention in (Get-Shuffled $Profiles)) {
            $order = @(Get-Shuffled @("A", "B", "C", "D"))
            foreach ($configuration in $order) {
                $script:runNumber++
                if ($script:runNumber -le $checkpoint.Count) {
                    $existing = $checkpoint[$script:runNumber - 1]
                    if ($existing.order_index -ne $script:runNumber -or $existing.set -ne $SetName -or
                        $existing.repetition -ne $rep -or $existing.contention -ne $contention -or
                        $existing.configuration -ne $configuration -or $existing.randomized_order -ne ($order -join "")) {
                        throw "Checkpoint differs from the planned order at trial $script:runNumber."
                    }
                    continue
                }
                if ($ValidateOnly) { continue }

                $stem = "{0}-{1}-r{2}-order{3}-{4}" -f $SetName, $contention, $rep, $script:runNumber, $configuration
                $baseStem = $stem
                $retry = 0
                while (Get-ChildItem -LiteralPath $OutputDirectory -Filter "$stem*" -File | Select-Object -First 1) {
                    $retry++
                    $stem = "$baseStem-resumed$retry"
                }
                $rawPath = Join-Path $OutputDirectory ($stem + ".csv")
                $stdoutPath = Join-Path $OutputDirectory ($stem + ".out")
                $stderrPath = Join-Path $OutputDirectory ($stem + ".err")
                $monitorPath = Join-Path $OutputDirectory ($stem + "-monitor.out")
                $monitorErrorPath = Join-Path $OutputDirectory ($stem + "-monitor.err")
                $monitorProcess = $null
                $monitorOutputTask = $null
                $monitorErrorTask = $null

                $monitorStatus = "not-run (default scheduling)"
                $recommendation = "not-applicable"
                try {
                    if ($configuration -ne "A") {
                        $monitorStart = New-Object System.Diagnostics.ProcessStartInfo
                        $monitorStart.FileName = $monitor
                        $monitorStart.Arguments = "--samples $monitorSamples --processes --analyze --recommend --diagnostics"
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
                    if ($monitorProcess -or $metadata.processor -ne "lowest permitted") {
                        $arguments += "$(if ($monitorProcess) { $monitorProcess.Id } else { 0 })"
                    }
                    if ($metadata.processor -ne "lowest permitted") { $arguments += $metadata.processor }
                    $benchStart = [System.Diagnostics.ProcessStartInfo]::new()
                    $benchStart.FileName = $experiment
                    $benchStart.Arguments = $arguments -join " "
                    $benchStart.UseShellExecute = $false
                    $benchStart.CreateNoWindow = $true
                    $benchStart.RedirectStandardOutput = $true
                    $benchStart.RedirectStandardError = $true
                    $bench = [System.Diagnostics.Process]::Start($benchStart)
                    try {
                        $benchOutput = $bench.StandardOutput.ReadToEndAsync()
                        $benchError = $bench.StandardError.ReadToEndAsync()
                        $runtimeLimit = $WarmupMilliseconds + 3 * $PhaseMilliseconds + $CooldownMilliseconds + 60000
                        if (-not $bench.WaitForExit($runtimeLimit)) {
                            $bench.Kill()
                            if (-not $bench.WaitForExit(5000)) { throw "Could not stop the owned experiment PID $($bench.Id)." }
                            throw "Experiment exceeded its runtime bound."
                        }
                        if ($bench.ExitCode -ne 0) {
                            throw "Experiment failed (exit $($bench.ExitCode)): $($benchError.Result)"
                        }
                    } finally {
                        Set-Content -LiteralPath $stdoutPath -Value $benchOutput.Result -Encoding UTF8
                        Set-Content -LiteralPath $stderrPath -Value $benchError.Result -Encoding UTF8
                        $bench.Dispose()
                    }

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
                                $recommendation = "none observed"
                            }
                        }
                        if ($monitorStatus -ne "exit-0") { throw "Live monitor status was $monitorStatus" }
                    }
                    $journalLeaks = @(Get-ChildItem -LiteralPath $OutputDirectory -Filter "phase4r3-journal-*.bin" -File)
                    if ($journalLeaks.Count -ne 0) {
                        throw "Temporary journal cleanup was not verified: $($journalLeaks.Name -join ', ')"
                    }

                    $summaries = @(Import-Csv -LiteralPath $rawPath | Where-Object { $_.record_type -eq "summary" })
                    $phase = $summaries | Where-Object phase -eq "intervention"
                    $post = $summaries | Where-Object phase -eq "post_restore"
                    if (-not $phase -or -not $post -or $summaries.Count -ne 3) { throw "Incomplete phase summaries in $rawPath" }
                    if ($configuration -eq "D") { $recommendation = $phase.priority_recommended }
                    $run = [ordered]@{
                        set = $SetName
                        status = "completed"
                        error = ""
                        contention = $contention
                        repetition = $rep
                        randomized_order = ($order -join "")
                        order_index = $script:runNumber
                        configuration = $configuration
                        policy_recommendation = $recommendation
                        monitoring_exit = $monitorStatus
                        intervention_samples = $phase.sample
                        execution_p95_ms = $phase.execution_p95_ms
                        sample_coverage = $phase.sample_coverage
                        expected_releases = $phase.expected_releases
                        measured_local_cpu_fraction = $phase.measured_local_cpu_fraction
                        pressure_history_seconds = $phase.pressure_history_seconds
                        failed_gates = $phase.failed_gates
                        comparable_windows = $phase.comparable_windows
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
                        coordinator_cpu_ms = $phase.coordinator_cpu_ms
                        monitor_working_set_bytes = $phase.monitor_working_set_bytes
                        monitor_private_bytes = $phase.monitor_private_bytes
                        watchdog_working_set_bytes = $phase.watchdog_working_set_bytes
                        watchdog_private_bytes = $phase.watchdog_private_bytes
                        phase_elapsed_ms = $phase.phase_elapsed_ms
                        journal_append_prepared_ms = $phase.journal_append_prepared_ms
                        journal_append_terminal_ms = $phase.journal_append_terminal_ms
                        journal_reconcile_ms = $phase.journal_reconcile_ms
                        priority_authorized = $phase.priority_authorized
                        priority_applied = $phase.priority_applied
                        priority_restored = $phase.priority_restored
                        evaluation = $phase.evaluation
                        evaluation_benefit_percent = $phase.estimated_latency_benefit_percent
                        throughput_cost_percent = $phase.background_throughput_cost_percent
                        evaluation_confidence = $phase.evaluation_confidence
                        lease_duration_ms = $phase.lease_duration_ms
                        early_evaluation = $phase.early_evaluation
                        journal_transition_ms = $phase.lease_transition_ms
                        background_units = $phase.background_units
                        post_p95_completion_ms = $post.completion_p95_ms
                        post_throughput = $post.throughput_units_per_second
                        raw_file = [IO.Path]::GetFileName($rawPath)
                    }
                } catch {
                    $run = [ordered]@{}
                    $run.set = $SetName
                    $run.status = "failed"
                    $run.error = $_.Exception.Message
                    $run.contention = $contention
                    $run.repetition = $rep
                    $run.randomized_order = ($order -join "")
                    $run.order_index = $script:runNumber
                    $run.configuration = $configuration
                    $run.raw_file = [IO.Path]::GetFileName($rawPath)
                    Write-Warning "$stem failed. $($run.error)"
                } finally {
                    if ($monitorProcess) {
                        if (-not $monitorProcess.HasExited) {
                            $monitorProcess.Kill()
                            if (-not $monitorProcess.WaitForExit(5000)) { throw "Monitor termination exceeded 5 seconds." }
                        }
                        if ($monitorOutputTask) {
                            Set-Content -LiteralPath $monitorPath -Value $monitorOutputTask.Result -Encoding UTF8
                            Set-Content -LiteralPath $monitorErrorPath -Value $monitorErrorTask.Result -Encoding UTF8
                        }
                        $monitorProcess.Dispose()
                    }
                }
                $results.Add([PSCustomObject]$run)
                $columns = @($results | ForEach-Object { $_.PSObject.Properties.Name } | Select-Object -Unique)
                $results | Select-Object -Property $columns |
                    Export-Csv -LiteralPath $summaryPath -NoTypeInformation -Encoding UTF8
                Write-Host ("{0} {1} {2} {3}: {4}; applied={5}; restored={6}" -f `
                    $SetName, $contention, $rep, $configuration, $run.evaluation,
                    $run.priority_applied, $run.priority_restored)
            }
        }
    }
}

$campaignLock = [IO.File]::Open((Join-Path $OutputDirectory "campaign.lock"), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    if ($Resume) {
        $lockedCheckpoint = @(Import-Csv -LiteralPath $summaryPath)
        if ($lockedCheckpoint.Count -ne $checkpoint.Count -or
            ($lockedCheckpoint | ConvertTo-Csv -NoTypeInformation | Out-String) -ne
            ($checkpoint | ConvertTo-Csv -NoTypeInformation | Out-String)) {
            throw "The recorded campaign changed before the resume lock was acquired."
        }
        Invoke-ExperimentSet -Count $Repeats -SetName "repeated" -ValidateOnly
        $runNumber = 0
        $random = [Random]::new($Seed)
        $results.AddRange($checkpoint)
        Write-Host "Resuming after $($checkpoint.Count) recorded trials."
    }

    $metadata | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $metadataPath -Encoding UTF8
    if (-not $SkipPilot) {
        Invoke-ExperimentSet -Count 1 -SetName "pilot"
        Assert-PilotQuality -Trials @($results.ToArray()) -Directory $OutputDirectory
    }
    if (-not $PilotOnly) {
        if ($Repeats -lt 5) { throw "Evaluation requires at least five paired repetitions." }
        if ($SkipPilot) {
            if ([string]::IsNullOrWhiteSpace($PilotEvidenceDirectory)) {
                throw "-SkipPilot requires -PilotEvidenceDirectory with passing pilot evidence."
            }
            $frozen = Get-Content -LiteralPath (Join-Path $PilotEvidenceDirectory "host-metadata.json") -Raw |
                ConvertFrom-Json
            foreach ($key in @('binaries_sha256', 'profiles', 'processor', 'warmup_ms', 'phase_ms', 'cooldown_ms')) {
                if (($metadata[$key] -join '|') -ne ($frozen.$key -join '|')) {
                    throw "Evaluation differs from the pilot for $key."
                }
            }
            $pilotTrials = @(Import-Csv -LiteralPath (Join-Path $PilotEvidenceDirectory "run-summary.csv"))
            Assert-PilotQuality -Trials $pilotTrials -Directory $PilotEvidenceDirectory
        }
        Invoke-ExperimentSet -Count $Repeats -SetName "repeated"
    }

    $metadata.finished_utc = (Get-Date).ToUniversalTime().ToString("o")
    $metadata | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $metadataPath -Encoding UTF8
    Write-Host "Raw runs and run summary saved in: $OutputDirectory"
} finally {
    $campaignLock.Dispose()
}
