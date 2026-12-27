param(
    [ValidateSet('Debug','Release')][string]$Configuration = 'Release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw 'Visual Studio Installer vswhere.exe was not found.' }
$vsPath = & $vswhere -latest -products '*' -property installationPath
if (-not $vsPath) { throw 'Visual Studio 2022 was not found.' }
$msbuild = Join-Path $vsPath 'MSBuild\Current\Bin\MSBuild.exe'
if (-not (Test-Path $msbuild)) { throw "MSBuild was not found: $msbuild" }

if ($Clean) {
    $buildPath = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'build'))
    $rootPath = [IO.Path]::GetFullPath($PSScriptRoot)
    if (-not $buildPath.StartsWith($rootPath, [StringComparison]::OrdinalIgnoreCase)) { throw "Refusing to clean a path outside the workspace: $buildPath" }
    if (Test-Path $buildPath) { Remove-Item -LiteralPath $buildPath -Recurse -Force }
}

& $msbuild (Join-Path $PSScriptRoot 'SysDashWidget.vcxproj') /m "/p:Configuration=$Configuration" /p:Platform=x64 /v:minimal /nologo
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host (Join-Path $PSScriptRoot "build\x64\$Configuration\SysDashWidget.exe")
