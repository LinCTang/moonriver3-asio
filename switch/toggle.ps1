$ErrorActionPreference = 'Stop'

function Show-Error([string]$Message) {
    try {
        Add-Type -AssemblyName System.Windows.Forms
        [System.Windows.Forms.MessageBox]::Show(
            $Message,
            'MoonRiver 3 Audio Mode',
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Warning) | Out-Null
    } catch {
    }
}

function Show-Mode([string]$Target) {
    try {
        Add-Type -AssemblyName System.Windows.Forms
        Add-Type -AssemblyName System.Drawing
        $ni = New-Object System.Windows.Forms.NotifyIcon
        $icoPath = Join-Path $PSScriptRoot 'toggle.ico'
        if (Test-Path -LiteralPath $icoPath) {
            $ni.Icon = [System.Drawing.Icon]::new($icoPath)
        } else {
            $ni.Icon = [System.Drawing.SystemIcons]::Information
        }
        $ni.BalloonTipTitle = 'MOONRIVER 3'
        if ($Target -eq 'ASIO') {
            $ni.BalloonTipText = 'Switched to ASIO (libusbK)'
        } else {
            $ni.BalloonTipText = 'Switched to PCM (usbaudio2)'
        }
        $ni.BalloonTipIcon = [System.Windows.Forms.ToolTipIcon]::Info
        $ni.Visible = $true
        $ni.ShowBalloonTip(3000)
        Start-Sleep -Milliseconds 4000
        $ni.Dispose()
    } catch {
    }
}

$createdNew = $false
$mutex = [System.Threading.Mutex]::new($true, 'Local\MoonRiver3AudioToggle', [ref]$createdNew)
if (-not $createdNew) {
    exit 0
}

try {
    $configPath = Join-Path $PSScriptRoot 'config.psd1'
    $config = if (Test-Path -LiteralPath $configPath) {
        Import-PowerShellDataFile -LiteralPath $configPath
    } else {
        @{ HardwareId = 'USB\VID_35D8&PID_43DA&MI_02'; AsioService = 'libusbK'; PcmService = 'usbaudio2' }
    }
    $hardwareId = [string]$config.HardwareId
    $asioService = [string]$config.AsioService
    $pcmService = [string]$config.PcmService

    $dev = Get-PnpDevice -PresentOnly -ErrorAction Stop |
        Where-Object { $_.InstanceId -like ($hardwareId + '*') } |
        Select-Object -First 1
    if (-not $dev) {
        Show-Error ('Device not found: ' + $hardwareId + '. Reconnect the DAC and try again.')
        exit 1
    }

    $service = [string]$dev.Service
    if ($service -ieq $asioService) {
        $target = 'PCM'
    } elseif ($service -ieq $pcmService) {
        $target = 'ASIO'
    } else {
        Show-Error ('Unsupported audio driver: "' + $service + '". Expected ' + $asioService + ' or ' + $pcmService + '.')
        exit 1
    }

    $request = Join-Path $PSScriptRoot 'request.ps1'
    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $p = Start-Process -FilePath $ps -ArgumentList @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-WindowStyle', 'Hidden',
        '-File', $request, '-Mode', $target
    ) -PassThru -Wait -WindowStyle Hidden
    if ($p.ExitCode -ne 0) {
        exit 1
    }

    Show-Mode $target
    exit 0
} catch {
    Show-Error ('Audio mode switch failed: ' + $_.Exception.Message)
    exit 1
} finally {
    try { $mutex.ReleaseMutex() } catch {
    }
}
