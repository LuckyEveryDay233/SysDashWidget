param(
    [string]$Binary = (Join-Path $PSScriptRoot 'build\x64\Release\SysDashWidget.exe'),
    [string]$Output = (Join-Path $PSScriptRoot 'out\verification\performance.json')
)
$ErrorActionPreference = 'Stop'
$binaryPath = (Resolve-Path -LiteralPath $Binary).Path
$logicalProcessors = [Environment]::ProcessorCount
$results = @()
foreach ($style in @('bars', 'ring', 'wave')) {
    $probe = $null
    try {
        $probe = Start-Process -FilePath $binaryPath -ArgumentList @('--hidden-performance-test', $style) -WorkingDirectory $PSScriptRoot -WindowStyle Hidden -PassThru
        Start-Sleep -Seconds 3
        $probe.Refresh()
        if ($probe.HasExited) { throw "Profiling process exited during warmup: $style" }
        $cpuStart = $probe.TotalProcessorTime.TotalMilliseconds
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $workingSet = @()
        $privateBytes = @()
        for ($sample = 0; $sample -lt 15; $sample++) {
            Start-Sleep -Seconds 1
            $probe.Refresh()
            if ($probe.HasExited) { throw "Profiling process exited during measurement: $style" }
            $workingSet += $probe.WorkingSet64 / 1MB
            $privateBytes += $probe.PrivateMemorySize64 / 1MB
        }
        $elapsedMs = $timer.Elapsed.TotalMilliseconds
        $cpuMs = $probe.TotalProcessorTime.TotalMilliseconds - $cpuStart
        $singleCore = 100 * $cpuMs / $elapsedMs
        $results += [pscustomobject]@{
            chart = $style
            warmup_seconds = 3
            measured_seconds = [Math]::Round($elapsedMs / 1000, 3)
            logical_processors = $logicalProcessors
            cpu_percent_total_machine = [Math]::Round($singleCore / $logicalProcessors, 3)
            cpu_percent_one_core = [Math]::Round($singleCore, 3)
            working_set_mb_average = [Math]::Round(($workingSet | Measure-Object -Average).Average, 2)
            working_set_mb_max = [Math]::Round(($workingSet | Measure-Object -Maximum).Maximum, 2)
            private_mb_average = [Math]::Round(($privateBytes | Measure-Object -Average).Average, 2)
            private_mb_max = [Math]::Round(($privateBytes | Measure-Object -Maximum).Maximum, 2)
        }
        if (-not $probe.WaitForExit(10000)) { throw "Profiling process did not shut down: $style" }
        $probe.Refresh()
        if ($probe.ExitCode -ne 0) { throw "Profiling failed: $style exit $($probe.ExitCode)" }
    } finally {
        # Only terminate a profiling process started by this invocation.
        if ($probe -and -not $probe.HasExited) {
            $probe.Kill()
            $probe.WaitForExit()
        }
    }
}
$report = [pscustomobject]@{
    binary = $binaryPath
    binary_sha256 = (Get-FileHash -LiteralPath $binaryPath -Algorithm SHA256).Hash
    timestamp_utc = [DateTime]::UtcNow.ToString('o')
    method = 'Hidden native layered HWND, CPU/RAM sampled at 250 ms, GPU/network sampled at 1 second, up-to-20 FPS chart renderer and pixel upload; 420x300 DIP at primary monitor DPI. No visible window, tray, configuration writes or elevation.'
    limits = 'Short measurement on this host only. Hidden HWND excludes visible desktop compositor/game FPS impact. Occlusion throttling is bypassed so rendering cost is included. Memory is not a VRAM measurement.'
    results = $results
}
$parent = Split-Path -Parent ([IO.Path]::GetFullPath($Output))
[IO.Directory]::CreateDirectory($parent) | Out-Null
$report | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $Output -Encoding utf8
$results | Format-Table -AutoSize
Write-Host "Performance report: $Output"
