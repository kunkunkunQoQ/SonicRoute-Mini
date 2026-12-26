[CmdletBinding()]
param(
    [ValidateSet('x64-debug', 'x64-release', 'x64-release-hybrid-ucrt', 'x64-mainline-aot-lib', 'arm64-release')]
    [string]$Preset = 'x64-release',
    [switch]$RunTests,
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$arch = if ($Preset -like 'arm64-*') { 'arm64' } else { 'x64' }

# Auto-discover MSVC + Windows SDK (matches mainline Set-Phase1Toolchain.ps1 logic)
$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio/Installer/vswhere.exe'
$vsRoot = & $vswhere -latest -all -products '*' -property installationPath
if (-not $vsRoot) { throw 'Visual Studio / MSVC Build Tools installation not found.' }

$toolsets = Get-ChildItem "$vsRoot\VC\Tools\MSVC" -Directory | Sort-Object { [version]$_.Name } -Descending
$msvc = $toolsets | Where-Object {
    (Test-Path "$($_.FullName)\bin\Hostx64\$arch\cl.exe") -and (Test-Path "$($_.FullName)\lib\$arch\libcmt.lib")
} | Select-Object -First 1
if (-not $msvc) { throw "MSVC toolset for $arch not found under $vsRoot." }

$sdkRoot = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Windows Kits\10'
$kit = Get-ChildItem "$sdkRoot\Lib" -Directory |
       Where-Object { $_.Name -match '^\d+\.' -and (Test-Path "$($_.FullName)\um\$arch\kernel32.lib") } |
       Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (-not $kit) { throw "Windows 10/11 SDK for $arch not found under $sdkRoot." }

$compilerBin = Join-Path $msvc.FullName "bin\Hostx64\$arch"
$hostBin     = Join-Path $msvc.FullName 'bin\Hostx64\x64'
$sdkBin      = Join-Path $sdkRoot "bin\$($kit.Name)\x64"
$sdkInc      = Join-Path $sdkRoot "Include\$($kit.Name)"
$sdkLib      = Join-Path $sdkRoot "Lib\$($kit.Name)"

$env:PATH    = "$compilerBin;$hostBin;$sdkBin;$env:PATH"
$env:INCLUDE = "$($msvc.FullName)\include;$sdkInc\ucrt;$sdkInc\shared;$sdkInc\um;$sdkInc\winrt"
$env:LIB     = "$($msvc.FullName)\lib\$arch;$sdkLib\ucrt\$arch;$sdkLib\um\$arch"
# Force English cl.exe /showIncludes prefix ("Note: including file:") so CMake NMake depfile
# scanning never breaks under non-English Windows codepages (prevents stale ABI-mismatched OBJs).
$env:VSLANG  = '1033'

$buildDir = Join-Path $repoRoot "build\$Preset"
if ($Clean -and (Test-Path -LiteralPath $buildDir)) {
    Write-Host "[Build-Mini] Cleaning $buildDir ..."
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}

$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $fallback = 'C:\Program Files\CMake\bin\cmake.exe'
    if (Test-Path -LiteralPath $fallback) { $cmake = $fallback }
}
if (-not $cmake) { throw 'cmake.exe not found on PATH.' }

Write-Host "[Build-Mini] MSVC $($msvc.Name) + Windows SDK $($kit.Name) ($arch)"
Push-Location -LiteralPath $repoRoot
try {
    Write-Host "[Build-Mini] Configuring preset '$Preset'..."
    & $cmake --preset $Preset -S "$repoRoot"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)." }

    Write-Host "[Build-Mini] Building preset '$Preset'..."
    & $cmake --build --preset $Preset
    if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)." }

    if ($RunTests -and ($Preset -eq 'x64-debug' -or $Preset -eq 'x64-release')) {
        $testPreset = if ($Preset -eq 'x64-debug') { 'x64-debug-tests' } else { 'x64-release-tests' }
        $ctest = Join-Path (Split-Path $cmake -Parent) 'ctest.exe'
        Write-Host "[Build-Mini] Running test preset '$testPreset'..."
        & $ctest --preset $testPreset --output-on-failure
        if ($LASTEXITCODE -ne 0) { throw "CTest failed ($LASTEXITCODE)." }
    }
} finally {
    Pop-Location
}

Write-Host "[Build-Mini] Done: $Preset"
