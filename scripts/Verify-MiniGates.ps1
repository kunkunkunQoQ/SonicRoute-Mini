[CmdletBinding()]
param(
    [string]$BuildDir = '',
    [string]$MainlineLibBuildDir = '',
    [switch]$SkipLifecycle
)

$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $BuildDir) {
    $BuildDir = Join-Path $repoRoot 'build\x64-release'
}
if (-not $MainlineLibBuildDir) {
    $MainlineLibBuildDir = Join-Path $repoRoot 'build\x64-mainline-aot-lib'
}

function Resolve-Artifact([string]$BaseDir, [string[]]$RelCandidates) {
    foreach ($r in $RelCandidates) {
        $p = Join-Path $BaseDir $r
        if (Test-Path -LiteralPath $p) { return $p }
    }
    return (Join-Path $BaseDir $RelCandidates[0])
}

$exePath = Resolve-Artifact $BuildDir @('src\app\SonicRouteMini.exe', 'src\app\Release\SonicRouteMini.exe')
$testExe = Resolve-Artifact $BuildDir @('tests\sr_tests.exe', 'tests\Release\sr_tests.exe')

$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsRoot = & $vswhere -latest -all -products '*' -property installationPath
$dumpbin = Get-ChildItem "$vsRoot\VC\Tools\MSVC" -Filter 'dumpbin.exe' -Recurse -ErrorAction SilentlyContinue |
           Where-Object { $_.FullName -match 'Hostx64\\x64\\dumpbin\.exe$' } |
           Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $dumpbin) { throw 'dumpbin.exe not found in VS MSVC installation.' }

$failures = New-Object System.Collections.Generic.List[string]

Write-Host '================ GATE 1: Binary Size (< 1.5 MB) ================'
if (-not (Test-Path -LiteralPath $exePath)) { throw "Missing EXE: $exePath" }
$sizeBytes = (Get-Item -LiteralPath $exePath).Length
$sizeKB = [math]::Round($sizeBytes / 1024.0, 1)
Write-Host "SonicRouteMini.exe: $sizeBytes bytes ($sizeKB KB)"
if ($sizeBytes -ge 1500000) {
    $failures.Add("Gate 1 FAIL: EXE size $sizeBytes >= 1,500,000 bytes")
} elseif ($sizeBytes -ge 1000000) {
    Write-Warning "Gate 1 WARN: EXE size $sizeBytes >= 1,000,000 bytes warning line"
} else {
    Write-Host 'Gate 1 PASS'
}

Write-Host '================ GATE 2: Zero 3rd-Party & Delay-Load Imports ================'
$importsText = (& $dumpbin /NOLOGO /IMPORTS "$exePath") -join "`n"
$dependentsText = (& $dumpbin /NOLOGO /DEPENDENTS "$exePath") -join "`n"
Write-Host $dependentsText

$eagerSection = ($importsText -split 'Section contains the following delay load imports:')[0]
$forbiddenEager = @('d2d1.dll','dwrite.dll','d3d11.dll','dxgi.dll','dcomp.dll','dwmapi.dll','uxtheme.dll','dbghelp.dll','windowscodecs.dll')
foreach ($dll in $forbiddenEager) {
    if ($eagerSection -match "(?im)^\s*$([regex]::Escape($dll))\s*$") {
        $failures.Add("Gate 2 FAIL: $dll is EAGERLY imported (must be delay-loaded or absent)")
    }
}
if ($importsText -match '(?im)\b(vcruntime140|msvcp140|concrt140|vcomp140)\b') {
    $failures.Add('Gate 2 FAIL: Dynamic VC++ Redistributable DLL imported in /MT build')
}
if ($importsText -match '(?im)\bwindowscodecs\.dll\b') {
    $failures.Add('Gate 2 FAIL: windowscodecs.dll (WIC) should not be referenced at all')
}
Write-Host 'Gate 2 checked.'

Write-Host '================ GATE 4: Unit, DSP Parity, RT Zero-Alloc & C11 ABI Tests ================'
if (-not (Test-Path -LiteralPath $testExe)) { throw "Missing test runner: $testExe" }
& $testExe
if ($LASTEXITCODE -ne 0) {
    $failures.Add("Gate 4 FAIL: sr_tests.exe exited with code $LASTEXITCODE")
} else {
    Write-Host 'Gate 4 PASS'
}

if (-not $SkipLifecycle) {
    Write-Host '================ GATES 3 & 5: Cold-Start Zero-D2D & VRAM Reclamation ================'
    $measureScript = Join-Path $PSScriptRoot 'Measure-MiniLifecycle.ps1'
    $m = & $measureScript -ExePath "$exePath" -Cycles 10 -ReclaimWaitSeconds 24
    if ($m.ColdStart.GfxDlls) {
        $failures.Add("Gate 3 FAIL: Graphics DLLs loaded at cold start: $($m.ColdStart.GfxDlls)")
    } else {
        Write-Host 'Gate 3 (Zero Graphics DLLs at Cold Start) PASS'
    }
    if ($m.ColdStart.VramBytes -gt 0) {
        $failures.Add("Gate 3 FAIL: Cold-start VRAM = $($m.ColdStart.VramBytes) bytes (expected 0)")
    }
    if ($m.ColdIdleCpuPct -gt 1.0) {
        Write-Warning "Gate 3 WARN: Cold idle CPU measured $($m.ColdIdleCpuPct)%"
    }
    if ($m.PostReclaim.VramBytes -gt 1048576) {
        $failures.Add("Gate 5 FAIL: Post-reclaim VRAM still $($m.PostReclaim.VramMB) MB (expected ~0 MB)")
    } else {
        Write-Host "Gate 5 (VRAM Reclaimed to $($m.PostReclaim.VramMB) MB) PASS"
    }
    $handleDelta = $m.PostReclaim.Handles - $m.ColdStart.Handles
    Write-Host "Handle delta (PostReclaim - ColdStart): $handleDelta"
}

Write-Host '================ MAINLINE ABI AUDIT (sonicroute_audio_core) ================'
$mainlineLib = Resolve-Artifact $MainlineLibBuildDir @('libs\audio_core\sonicroute_audio_core.lib', 'libs\audio_core\Release\sonicroute_audio_core.lib')
$mainlineDll = Resolve-Artifact $MainlineLibBuildDir @('libs\audio_core\SonicRoute.AudioCore.dll', 'libs\audio_core\Release\SonicRoute.AudioCore.dll')
if (Test-Path -LiteralPath $mainlineLib) {
    $dirText = (& $dumpbin /NOLOGO /DIRECTIVES "$mainlineLib") -join "`n"
    if ($dirText -match '(?i)MSVCRT') {
        $failures.Add('Mainline ABI FAIL: sonicroute_audio_core.lib links MSVCRT instead of LIBCMT (/MT)')
    }
    $hdrText = (& $dumpbin /NOLOGO /HEADERS "$mainlineLib" | Select-Object -First 40) -join "`n"
    if ($hdrText -match 'ANON OBJECT HEADER') {
        $failures.Add('Mainline ABI FAIL: sonicroute_audio_core.lib contains /GL LTCG bitcode (must be clean COFF)')
    } else {
        Write-Host 'Mainline static .lib (/MT, clean COFF, no /GL) PASS'
    }
}
if (Test-Path -LiteralPath $mainlineDll) {
    $expText = (& $dumpbin /NOLOGO /EXPORTS "$mainlineDll") -join "`n"
    $badExports = @()
    foreach ($line in ($expText -split "`n")) {
        if ($line -match '^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') {
            $sym = $Matches[1]
            if ($sym -notlike 'sr_*') { $badExports += $sym }
        }
    }
    if ($badExports.Count -gt 0) {
        $failures.Add("Mainline DLL FAIL: Non-sr_* exports leaked: $($badExports -join ', ')")
    } else {
        Write-Host 'Mainline DLL exports (strict sr_* allowlist) PASS'
    }
}

Write-Host '========================================================================='
if ($failures.Count -gt 0) {
    foreach ($f in $failures) { Write-Error $f }
    exit 1
}
Write-Host 'ALL VERIFICATION GATES PASSED!'
