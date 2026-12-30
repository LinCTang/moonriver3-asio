[CmdletBinding()]
param(
    [string]$InstallDirectory = (Join-Path $env:ProgramData 'MoonRiver3Switch')
)

$ErrorActionPreference = 'Stop'
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this script as Administrator.'
}

$taskName = 'MoonRiver3SwitchHelper'
if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
    Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
}

$desktop = [Environment]::GetFolderPath('Desktop')
foreach ($name in @('MOONRIVER 3 Audio Mode.lnk', 'MOONRIVER 3 - ASIO.lnk', 'MOONRIVER 3 - PCM.lnk')) {
    $shortcut = Join-Path $desktop $name
    if (Test-Path -LiteralPath $shortcut) {
        Remove-Item -LiteralPath $shortcut -Force
    }
}

$public = Join-Path $env:PUBLIC 'MoonRiver3Switch'
$install = [IO.Path]::GetFullPath($InstallDirectory)
$expected = [IO.Path]::GetFullPath((Join-Path $env:ProgramData 'MoonRiver3Switch'))
if ($install -eq $expected -and (Test-Path -LiteralPath $install)) {
    Remove-Item -LiteralPath $install -Recurse -Force
}
if (Test-Path -LiteralPath $public) {
    Remove-Item -LiteralPath $public -Recurse -Force
}
Write-Host 'Toggle helper and shortcut removed. Device driver binding is unchanged.'
