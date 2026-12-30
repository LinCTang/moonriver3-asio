param(
    [ValidateSet('ASIO', 'PCM')]
    [string]$Target
)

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

function Get-RunningAudioClients {
    return @(Get-Process -Name 'AppleMusic', 'AMPLibraryAgent', 'am-exclusive-broker' -ErrorAction SilentlyContinue)
}

$createdNew = $false
$mutex = [System.Threading.Mutex]::new($true, 'Local\MoonRiver3AudioToggle', [ref]$createdNew)
if (-not $createdNew) {
    exit 0
}
$mutexReleased = $false

try {
    $configPath = Join-Path $PSScriptRoot 'config.psd1'
    $config = @{
        HardwareId = 'USB\VID_35D8&PID_43DA&MI_02'
        AsioService = 'libusbK'
        PcmService = 'usbaudio2'
    }
    if (Test-Path -LiteralPath $configPath -PathType Leaf) {
        # This entry point can be started by Explorer with a different module
        # search path than the user's PowerShell session. Read the three values
        # needed here directly instead of relying on module auto-loading.
        $configText = [IO.File]::ReadAllText($configPath)
        foreach ($name in @('HardwareId', 'AsioService', 'PcmService')) {
            if ($configText -match ("(?m)^\s*" + [regex]::Escape($name) + "\s*=\s*'([^']*)'\s*$")) {
                $config[$name] = $Matches[1]
            }
        }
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
        $current = 'ASIO'
    } elseif ($service -ieq $pcmService) {
        $current = 'PCM'
    } else {
        Show-Error ('Unsupported audio driver: "' + $service + '". Expected ' + $asioService + ' or ' + $pcmService + '.')
        exit 1
    }
    $clients = Get-RunningAudioClients
    if ($clients.Count -gt 0) {
        $names = ($clients | Select-Object -ExpandProperty ProcessName -Unique) -join ', '
        Show-Error ('Quit Apple Music completely before switching audio modes. Still running: ' + $names + '. Quit it from the tray, then click the shortcut again.')
        exit 1
    }
    if ($Target) {
        $next = $Target
    } elseif ($current -eq 'ASIO') {
        $next = 'PCM'
    } else {
        $next = 'ASIO'
    }

    $request = Join-Path $PSScriptRoot 'request.ps1'
    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $p = Start-Process -FilePath $ps -ArgumentList @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-WindowStyle', 'Hidden',
        '-File', $request, '-Mode', $next
    ) -PassThru -Wait -WindowStyle Hidden
    if ($p.ExitCode -ne 0) {
        exit 1
    }

    # The mode change is complete. Release the single-instance guard before
    # the notification wait so the next click is not silently ignored.
    try {
        $mutex.ReleaseMutex()
        $mutexReleased = $true
    } catch {
    }
    Show-Mode $next
    exit 0
} catch {
    Show-Error ('Audio mode switch failed: ' + $_.Exception.Message)
    exit 1
} finally {
    if (-not $mutexReleased) {
        try { $mutex.ReleaseMutex() } catch {
        }
    }
}
