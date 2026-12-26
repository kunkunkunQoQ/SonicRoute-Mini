[CmdletBinding()]
param(
    [string]$ExePath = '',
    [int]$Cycles = 10,
    [int]$ReclaimWaitSeconds = 24
)

$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $ExePath) {
    $candidates = @(
        (Join-Path $repoRoot 'build\x64-release\src\app\SonicRouteMini.exe'),
        (Join-Path $repoRoot 'build\vs2022-x64\src\app\Release\SonicRouteMini.exe')
    )
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c) { $ExePath = $c; break }
    }
}
if (-not $ExePath -or -not (Test-Path -LiteralPath $ExePath)) {
    throw "SonicRouteMini.exe not found."
}

Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class SrMiniProcStats {
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_MEMORY_COUNTERS_EX {
        public uint cb;
        public uint PageFaultCount;
        public UIntPtr PeakWorkingSetSize;
        public UIntPtr WorkingSetSize;
        public UIntPtr QuotaPeakPagedPoolUsage;
        public UIntPtr QuotaPagedPoolUsage;
        public UIntPtr QuotaPeakNonPagedPoolUsage;
        public UIntPtr QuotaNonPagedPoolUsage;
        public UIntPtr PagefileUsage;
        public UIntPtr PeakPagefileUsage;
        public UIntPtr PrivateUsage;
    }
    [DllImport("psapi.dll", SetLastError = true)]
    public static extern bool GetProcessMemoryInfo(IntPtr hProcess, out PROCESS_MEMORY_COUNTERS_EX ppsmemCounters, uint cb);
    [DllImport("user32.dll")]
    public static extern uint GetGuiResources(IntPtr hProcess, uint uiFlags);
}
"@

function Get-ProcessSnapshot([System.Diagnostics.Process]$Proc) {
    $Proc.Refresh()
    $pmc = New-Object SrMiniProcStats+PROCESS_MEMORY_COUNTERS_EX
    $pmc.cb = [uint32][Runtime.InteropServices.Marshal]::SizeOf($pmc)
    [void][SrMiniProcStats]::GetProcessMemoryInfo($Proc.Handle, [ref]$pmc, $pmc.cb)
    $gdi = [SrMiniProcStats]::GetGuiResources($Proc.Handle, 0)
    $usr = [SrMiniProcStats]::GetGuiResources($Proc.Handle, 1)

    $vramBytes = 0L
    try {
        $rows = Get-CimInstance -ClassName Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -like "pid_$($Proc.Id)_*" }
        foreach ($r in $rows) { $vramBytes += [int64]$r.DedicatedUsage }
    } catch {}

    $gfxDlls = @()
    $watchList = @('d2d1.dll','dwrite.dll','d3d11.dll','dxgi.dll','dcomp.dll','windowscodecs.dll')
    try {
        foreach ($m in $Proc.Modules) {
            $name = $m.ModuleName.ToLowerInvariant()
            if ($watchList -contains $name) { $gfxDlls += $name }
        }
    } catch {}

    return [PSCustomObject]@{
        Pid          = $Proc.Id
        WorkingSetMB = [math]::Round($pmc.WorkingSetSize.ToUInt64() / 1MB, 2)
        PrivateMB    = [math]::Round($pmc.PrivateUsage.ToUInt64() / 1MB, 2)
        Handles      = $Proc.HandleCount
        GdiObjects   = $gdi
        UserObjects  = $usr
        VramMB       = [math]::Round($vramBytes / 1MB, 2)
        VramBytes    = $vramBytes
        GfxDlls      = ($gfxDlls -join ',')
        CpuSec       = $Proc.TotalProcessorTime.TotalSeconds
    }
}

$tempData = Join-Path ([IO.Path]::GetTempPath()) ("sr-mini-measure-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tempData -Force | Out-Null
$prevEnv = $env:SONICROUTE_MINI_DATA_DIR
$env:SONICROUTE_MINI_DATA_DIR = $tempData
$proc = $null

try {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $ExePath
    $psi.Arguments = '--minimized'
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables['SONICROUTE_MINI_DATA_DIR'] = $tempData
    $proc = [System.Diagnostics.Process]::Start($psi)

    Start-Sleep -Milliseconds 2200
    if ($proc.HasExited) { throw "Process exited prematurely during cold start (code $($proc.ExitCode))." }

    $cold0 = Get-ProcessSnapshot $proc
    Start-Sleep -Seconds 2
    $cold1 = Get-ProcessSnapshot $proc
    $coldIdleCpuPct = [math]::Round((($cold1.CpuSec - $cold0.CpuSec) / (2.0 * [Environment]::ProcessorCount)) * 100.0, 3)

    Write-Host "[Measure] Cold-Start Tray:" ($cold1 | ConvertTo-Json -Compress) "IdleCpuPct=$coldIdleCpuPct%"

    & $ExePath --control open-panel | Out-Null
    Start-Sleep -Milliseconds 900
    $warm = Get-ProcessSnapshot $proc
    Write-Host "[Measure] Warm Panel Open:" ($warm | ConvertTo-Json -Compress)

    for ($i = 1; $i -le $Cycles; $i++) {
        & $ExePath --control close-panel | Out-Null
        Start-Sleep -Milliseconds 180
        & $ExePath --control open-panel | Out-Null
        Start-Sleep -Milliseconds 220
    }
    $afterStressOpen = Get-ProcessSnapshot $proc
    Write-Host "[Measure] After $Cycles cycles (open):" ($afterStressOpen | ConvertTo-Json -Compress)

    & $ExePath --control close-panel | Out-Null
    Write-Host "[Measure] Waiting ${ReclaimWaitSeconds}s for 4-state GPU/VRAM reclamation..."
    Start-Sleep -Seconds $ReclaimWaitSeconds
    $reclaimed0 = Get-ProcessSnapshot $proc
    Start-Sleep -Seconds 2
    $reclaimed1 = Get-ProcessSnapshot $proc
    $postIdleCpuPct = [math]::Round((($reclaimed1.CpuSec - $reclaimed0.CpuSec) / (2.0 * [Environment]::ProcessorCount)) * 100.0, 3)
    Write-Host "[Measure] Post-Reclaim Idle:" ($reclaimed1 | ConvertTo-Json -Compress) "IdleCpuPct=$postIdleCpuPct%"

    $report = [PSCustomObject]@{
        ColdStart       = $cold1
        ColdIdleCpuPct  = $coldIdleCpuPct
        WarmOpen        = $warm
        AfterCyclesOpen = $afterStressOpen
        PostReclaim     = $reclaimed1
        PostIdleCpuPct  = $postIdleCpuPct
    }

    & $ExePath --control exit | Out-Null
    if (-not $proc.WaitForExit(4000)) { $proc.Kill() }

    return $report
} finally {
    if ($proc -and -not $proc.HasExited) {
        try { $proc.Kill() } catch {}
    }
    if ($null -eq $prevEnv) { Remove-Item Env:SONICROUTE_MINI_DATA_DIR -ErrorAction SilentlyContinue }
    else { $env:SONICROUTE_MINI_DATA_DIR = $prevEnv }
    Remove-Item -LiteralPath $tempData -Recurse -Force -ErrorAction SilentlyContinue
}
