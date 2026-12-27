param(
    [ValidateSet('Debug','Release')][string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
$binary = Join-Path $PSScriptRoot "build\x64\$Configuration\SysDashWidget.exe"
if (-not (Test-Path -LiteralPath $binary)) {
    throw 'Build the project with build.ps1 first.'
}
$diagnosticDirectory = Join-Path $PSScriptRoot 'out\verification'

function Invoke-HiddenDiagnostic([string]$Arguments, [int]$ExpectedExitCode = 0) {
    $probe = Start-Process -FilePath $binary -ArgumentList $Arguments -WorkingDirectory $PSScriptRoot -WindowStyle Hidden -PassThru
    if (-not $probe.WaitForExit(45000)) {
        $probe.Kill()
        $probe.WaitForExit()
        throw "Diagnostic timed out: $Arguments"
    }
    $probe.Refresh()
    if ($probe.ExitCode -ne $ExpectedExitCode) {
        throw "Diagnostic failed with exit code $($probe.ExitCode): $Arguments"
    }
    Write-Host "PASS $Arguments (exit $($probe.ExitCode))"
}

Invoke-HiddenDiagnostic '--chart-motion-test'
Invoke-HiddenDiagnostic '--network-display-test'
Invoke-HiddenDiagnostic '--settings-compatibility-test'
Invoke-HiddenDiagnostic '--desktop-layer-test'
Invoke-HiddenDiagnostic '--memory-ui-test'
Invoke-HiddenDiagnostic ('--settings-ui-test "{0}"' -f $diagnosticDirectory)
Invoke-HiddenDiagnostic '--hidden-smoke-test'
Invoke-HiddenDiagnostic ('--diagnose "{0}"' -f $diagnosticDirectory)
Invoke-HiddenDiagnostic '--elevated-memory-helper' 2
Invoke-HiddenDiagnostic '--invalid-option' 2
Invoke-HiddenDiagnostic '--export-png' 2

$samples = @(Import-Csv -LiteralPath (Join-Path $diagnosticDirectory 'metrics.csv'))
if ($samples.Count -ne 12) { throw 'Expected exactly twelve real metric samples.' }
for ($theme = 0; $theme -lt 3; $theme++) {
    for ($chart = 0; $chart -lt 3; $chart++) {
        $png = Join-Path $diagnosticDirectory "widget-$chart-$theme.png"
        if (-not (Test-Path -LiteralPath $png) -or (Get-Item -LiteralPath $png).Length -lt 100) {
            throw "Missing renderer output: $png"
        }
    }
}
$pngs = @(Get-ChildItem -LiteralPath $diagnosticDirectory -File | Where-Object {
    $_.Name -match '^widget-[0-2]-[0-2]\.png$'
})
if ($pngs.Count -ne 9) {
    throw "Expected exactly nine chart/theme PNG exports; found $($pngs.Count)."
}
Write-Host "PASS twelve samples and nine transparent chart/theme PNG exports: $diagnosticDirectory"
foreach ($name in @('widget-memory-busy.png','widget-memory-complete.png','widget-memory-hover.png')) {
    $path = Join-Path $diagnosticDirectory $name
    if (-not (Test-Path -LiteralPath $path) -or (Get-Item -LiteralPath $path).Length -lt 100) {
        throw "Missing memory action renderer output: $path"
    }
}
Write-Host "PASS memory action busy/completion PNG exports: $diagnosticDirectory"
$ramPreview = Join-Path $diagnosticDirectory 'widget-ram-current-sample.png'
if (-not (Test-Path -LiteralPath $ramPreview) -or (Get-Item -LiteralPath $ramPreview).Length -lt 100) {
    throw 'Missing real-sample used/total RAM readout preview.'
}
Write-Host 'PASS real-sample RAM readout preview'
foreach ($case in @('idle','bytes','kilobytes','megabytes','wide','missing','ring-300kb-100mbps','ring-full-link')) {
    $path = Join-Path $diagnosticDirectory "widget-net-$case.png"
    if (-not (Test-Path -LiteralPath $path) -or (Get-Item -LiteralPath $path).Length -lt 100) {
        throw "Missing NET readout renderer output: $path"
    }
}
Write-Host 'PASS six fixed-rate NET readout and two network-ring scale PNG exports'
foreach ($dpi in @(96,144,192)) {
    foreach ($page in @(0,1,2)) {
        $path = Join-Path $diagnosticDirectory "settings-$page-$dpi.png"
        if (-not (Test-Path -LiteralPath $path) -or (Get-Item -LiteralPath $path).Length -lt 100) {
            throw "Missing settings page renderer output: $path"
        }
    }
}
Write-Host 'PASS settings navigation, apply/cancel, validation and 96/144/192 DPI exports'
