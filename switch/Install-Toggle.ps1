[CmdletBinding()]
param(
    [string]$InstallDirectory = (Join-Path $env:ProgramData 'MoonRiver3Switch'),
    [string]$AsioInf = '',
    [string]$DevconPath = '',
    [switch]$NoDesktopShortcut,
    [switch]$NoStart
)

$ErrorActionPreference = 'Stop'
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this script as Administrator.'
}

$install = [IO.Path]::GetFullPath($InstallDirectory)
New-Item -ItemType Directory -Path $install -Force | Out-Null
foreach ($name in @('toggle.ps1', 'request.ps1', 'helper.ps1', 'config.psd1', 'toggle.ico')) {
    $source = Join-Path $PSScriptRoot $name
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        throw ('Missing source file: ' + $source)
    }
    Copy-Item -LiteralPath $source -Destination (Join-Path $install $name) -Force
}

$asioInfRelative = ''
if ($AsioInf) {
    $asioInfFull = (Resolve-Path -LiteralPath $AsioInf).Path
    $driverDir = Join-Path $install 'driver'
    New-Item -ItemType Directory -Path $driverDir -Force | Out-Null
    $sourceDir = Split-Path -Parent $asioInfFull
    foreach ($file in Get-ChildItem -LiteralPath $sourceDir -File |
        Where-Object { $_.Extension -in '.inf', '.sys', '.cat' }) {
        Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $driverDir $file.Name) -Force
    }
    $asioInfRelative = Join-Path 'driver' (Split-Path -Leaf $asioInfFull)
}

$devconRelative = ''
if ($DevconPath) {
    $devconFull = (Resolve-Path -LiteralPath $DevconPath).Path
    Copy-Item -LiteralPath $devconFull -Destination (Join-Path $install 'devcon.exe') -Force
    $devconRelative = 'devcon.exe'
}

$sourceConfig = Import-PowerShellDataFile -LiteralPath (Join-Path $PSScriptRoot 'config.psd1')
$hardwareId = [string]$sourceConfig.HardwareId
$asioService = [string]$sourceConfig.AsioService
$pcmService = [string]$sourceConfig.PcmService
$amExclusiveIni = [string]$sourceConfig.AmExclusiveIni
$asioOutputDevice = [string]$sourceConfig.AsioOutputDevice
$pcmOutputDevice = [string]$sourceConfig.PcmOutputDevice
$configText = @"
@{
    HardwareId = '$($hardwareId -replace "'", "''")'
    AsioService = '$($asioService -replace "'", "''")'
    PcmService = '$($pcmService -replace "'", "''")'
    AsioInf = '$($asioInfRelative -replace "'", "''")'
    DevconPath = '$($devconRelative -replace "'", "''")'
    AmExclusiveIni = '$($amExclusiveIni -replace "'", "''")'
    AsioOutputDevice = '$($asioOutputDevice -replace "'", "''")'
    PcmOutputDevice = '$($pcmOutputDevice -replace "'", "''")'
}
"@
Set-Content -LiteralPath (Join-Path $install 'config.psd1') -Value $configText -Encoding UTF8

$public = Join-Path $env:PUBLIC 'MoonRiver3Switch'
New-Item -ItemType Directory -Path $public -Force | Out-Null
try {
    & icacls.exe $install /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
} catch {
    Write-Warning ('Could not tighten directory permissions: ' + $_.Exception.Message)
}

$taskName = 'MoonRiver3SwitchHelper'
$existing = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
if ($existing) {
    Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
}
$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$argument = '-NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "' + (Join-Path $install 'helper.ps1') + '"'
$action = New-ScheduledTaskAction -Execute $ps -Argument $argument
$triggers = @(
    (New-ScheduledTaskTrigger -AtStartup),
    (New-ScheduledTaskTrigger -AtLogOn)
)
$taskPrincipal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $triggers -Principal $taskPrincipal -Settings $settings -Force | Out-Null
if (-not $NoStart) {
    Start-ScheduledTask -TaskName $taskName
}

if (-not $NoDesktopShortcut) {
    $desktop = [Environment]::GetFolderPath('Desktop')
    $shell = New-Object -ComObject WScript.Shell
    $baseArguments = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + (Join-Path $install 'toggle.ps1') + '"'
    $shortcuts = @(
        @{
            Name = 'MOONRIVER 3 Audio Mode.lnk'
            Arguments = $baseArguments
            Description = 'Switch MOONRIVER 3 between ASIO (libusbK) and PCM (usbaudio2)'
        },
        @{
            Name = 'MOONRIVER 3 - ASIO.lnk'
            Arguments = $baseArguments + ' -Target ASIO'
            Description = 'Switch MOONRIVER 3 to ASIO (libusbK)'
        },
        @{
            Name = 'MOONRIVER 3 - PCM.lnk'
            Arguments = $baseArguments + ' -Target PCM'
            Description = 'Switch MOONRIVER 3 to PCM (usbaudio2)'
        }
    )
    foreach ($definition in $shortcuts) {
        $shortcutPath = Join-Path $desktop $definition.Name
        $shortcut = $shell.CreateShortcut($shortcutPath)
        $shortcut.TargetPath = $ps
        $shortcut.Arguments = $definition.Arguments
        $shortcut.WorkingDirectory = $install
        $shortcut.IconLocation = Join-Path $install 'toggle.ico'
        $shortcut.Description = $definition.Description
        $shortcut.Save()
        Write-Host ('Desktop shortcut: ' + $shortcutPath)
    }
}

Write-Host ('Installed toggle runtime: ' + $install)
Write-Host ('Scheduled task: ' + $taskName)
Write-Host 'Click the desktop shortcut to toggle modes.'
