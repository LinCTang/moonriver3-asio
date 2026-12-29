# install_mr3audio.ps1 - Install or rollback MOONRIVER 3 Unified Kernel Audio Driver (mr3audio.sys)
# Usage:
#   powershell -ExecutionPolicy Bypass -File install_mr3audio.ps1            # install mr3audio.sys
#   powershell -ExecutionPolicy Bypass -File install_mr3audio.ps1 -Rollback  # restore usbaudio2

param(
    [switch]$Rollback
)

$ErrorActionPreference = 'Stop'
$devcon = 'C:\Program Files (x86)\Windows Kits\10\Tools\10.0.26100.0\x64\devcon.exe'
if (-not (Test-Path $devcon)) {
    $devcon = 'C:\ProgramData\MoonRiver3Switch\devcon.exe'
}
$hwid = 'USB\VID_35D8&PID_43DA&MI_02'

if ($Rollback) {
    Write-Host "[Rollback] Restoring $hwid to Windows usbaudio2.inf..."
    & $devcon update 'C:\Windows\INF\usbaudio2.inf' $hwid
    Start-Sleep -Seconds 2
    Get-PnpDevice -InstanceId 'USB\VID_35D8&PID_43DA*' | Format-Table InstanceId, Status, Class, FriendlyName, Service -AutoSize
    Get-PnpDevice -Class AudioEndpoint -Status OK | Where-Object { $_.FriendlyName -match 'MOONRIVER' } | Format-Table Status, FriendlyName -AutoSize
    exit 0
}

# Verify runtime TESTSIGN flag (0x02) before switching
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public class Mr3CiCheck {
    [StructLayout(LayoutKind.Sequential)]
    public struct SYSTEM_CODEINTEGRITY_INFORMATION { public uint Length; public uint CodeIntegrityOptions; }
    [DllImport("ntdll.dll")]
    public static extern int NtQuerySystemInformation(int cls, ref SYSTEM_CODEINTEGRITY_INFORMATION info, int len, out int retLen);
}
'@
$ci = New-Object Mr3CiCheck+SYSTEM_CODEINTEGRITY_INFORMATION
$ci.Length = 8
$rl = 0
[void][Mr3CiCheck]::NtQuerySystemInformation(103, [ref]$ci, 8, [ref]$rl)
if (($ci.CodeIntegrityOptions -band 2) -eq 0) {
    Write-Error ("Kernel TESTSIGN is NOT active in the running OS (CodeIntegrityOptions=0x{0:X8}). " +
                 "Run 'bcdedit /set testsigning on' as Administrator and reboot first.") -f $ci.CodeIntegrityOptions
}

$inf = Join-Path $PSScriptRoot 'pkg\mr3audio.inf'
if (-not (Test-Path $inf)) {
    Write-Error "Built driver package not found at $inf. Run build_kernel.bat first."
}

Write-Host "[1/2] Adding and installing $inf..."
pnputil /add-driver $inf /install
& $devcon update $inf $hwid
Start-Sleep -Seconds 2

Write-Host "[2/2] Verifying PnP device and Windows Audio Endpoint..."
Get-PnpDevice -InstanceId 'USB\VID_35D8&PID_43DA*' | Format-Table InstanceId, Status, Class, FriendlyName, Service -AutoSize
Get-PnpDevice -Class AudioEndpoint -Status OK | Where-Object { $_.FriendlyName -match 'MOONRIVER' } | Format-Table Status, FriendlyName -AutoSize
