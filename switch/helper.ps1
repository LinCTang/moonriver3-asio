$ErrorActionPreference = 'Stop'

$root = $PSScriptRoot
$public = Join-Path $env:PUBLIC 'MoonRiver3Switch'
$requestPath = Join-Path $public 'request.txt'
$statusPath = Join-Path $public 'status.txt'
$logPath = Join-Path $root 'switch.log'
$config = Import-PowerShellDataFile -LiteralPath (Join-Path $root 'config.psd1')
$hardwareId = [string]$config.HardwareId
$serviceByMode = @{
    ASIO = [string]$config.AsioService
    PCM  = [string]$config.PcmService
}

function Write-Log([string]$Text) {
    try {
        $line = '{0} {1}' -f (Get-Date).ToString('yyyy-MM-dd HH:mm:ss.fff'), $Text
        Add-Content -LiteralPath $logPath -Value $line -Encoding ASCII
    } catch {
    }
}

function Resolve-AsioInf {
    $configured = [string]$config.AsioInf
    if ($configured) {
        if (-not [IO.Path]::IsPathRooted($configured)) {
            $configured = Join-Path $root $configured
        }
        if (Test-Path -LiteralPath $configured -PathType Leaf) {
            return (Resolve-Path -LiteralPath $configured).Path
        }
        Write-Log ('Configured AsioInf not found: ' + $configured)
    }

    # General path: find the driver package Windows already has for libusbK
    # and this hardware ID. This avoids bundling libusbK binaries.
    $infCandidates = Get-ChildItem -Path (Join-Path $env:SystemRoot 'INF\oem*.inf') -ErrorAction SilentlyContinue |
        Where-Object {
            (Select-String -LiteralPath $_.FullName -Pattern 'libusbK' -SimpleMatch -Quiet -ErrorAction SilentlyContinue) -and
            (Select-String -LiteralPath $_.FullName -Pattern $hardwareId -SimpleMatch -Quiet -ErrorAction SilentlyContinue)
        } |
        Sort-Object LastWriteTime -Descending
    if ($infCandidates) {
        return $infCandidates[0].FullName
    }
    return ''
}

function Resolve-Devcon {
    $configured = [string]$config.DevconPath
    $candidates = @()
    if ($configured) {
        if (-not [IO.Path]::IsPathRooted($configured)) {
            $configured = Join-Path $root $configured
        }
        $candidates += $configured
    }
    $candidates += (Join-Path $root 'devcon.exe')
    $command = Get-Command 'devcon.exe' -ErrorAction SilentlyContinue
    if ($command) { $candidates += $command.Source }
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }
    return ''
}

function Get-TargetDevice {
    try {
        return Get-PnpDevice -PresentOnly -ErrorAction Stop |
            Where-Object { $_.InstanceId -like ($hardwareId + '*') } |
            Select-Object -First 1
    } catch {
        Write-Log ('Get-PnpDevice failed: ' + $_.Exception.Message)
        return $null
    }
}

function Write-Status([string]$Id, [string]$Mode, [bool]$Success, [string]$Service, [string]$Message) {
    try {
        $tmp = Join-Path $public 'status.tmp'
        $text = @(
            "id=$Id",
            "mode=$Mode",
            "success=$([int]$Success)",
            "service=$Service",
            "message=$Message",
            "time=$((Get-Date).ToString('yyyy-MM-dd HH:mm:ss'))"
        ) -join "`r`n"
        Set-Content -LiteralPath $tmp -Value $text -Encoding ASCII
        Move-Item -LiteralPath $tmp -Destination $statusPath -Force
    } catch {
        Write-Log ('Status write failed: ' + $_.Exception.Message)
    }
}

$createdNew = $false
$mutex = [System.Threading.Mutex]::new($true, 'Global\MoonRiver3SwitchHelper', [ref]$createdNew)
if (-not $createdNew) {
    Write-Log 'Another helper is already running; exiting.'
    exit 0
}

Write-Log ('Helper started, user=' + $env:USERNAME + ', pid=' + $PID)

while ($true) {
    try {
        if (Test-Path -LiteralPath $requestPath) {
            $raw = [string](Get-Content -LiteralPath $requestPath -Raw -ErrorAction SilentlyContinue)
            Remove-Item -LiteralPath $requestPath -Force -ErrorAction SilentlyContinue
            $raw = $raw.Trim()
            if ($raw) {
                $parts = $raw -split '\|', 2
                if ($parts.Count -eq 2) {
                    $id = $parts[0].Trim()
                    $mode = $parts[1].Trim().ToUpperInvariant()
                    if ($serviceByMode.ContainsKey($mode)) {
                        Write-Log ("Request $id for $mode")
                        $dev = Get-TargetDevice
                        if (-not $dev) {
                            Write-Log 'Device not present.'
                            Write-Status $id $mode $false '' 'device not present'
                        } else {
                            $currentService = [string]$dev.Service
                            $targetService = [string]$serviceByMode[$mode]
                            if ($currentService -ieq $targetService) {
                                Write-Log ("Already in $mode ($currentService)")
                                Write-Status $id $mode $true $currentService 'already active'
                            } else {
                                $inf = if ($mode -eq 'ASIO') {
                                    Resolve-AsioInf
                                } else {
                                    Join-Path $env:SystemRoot 'INF\usbaudio2.inf'
                                }
                                $devcon = Resolve-Devcon
                                if (-not $inf -or -not (Test-Path -LiteralPath $inf -PathType Leaf)) {
                                    $message = if ($mode -eq 'ASIO') {
                                        'No libusbK INF found. Install libusbK (for example with Zadig) once, or re-run the installer with -AsioInf.'
                                    } else {
                                        'Windows usbaudio2.inf was not found.'
                                    }
                                    Write-Log $message
                                    Write-Status $id $mode $false $currentService $message
                                } elseif (-not $devcon) {
                                    $message = 'devcon.exe was not found. Put devcon.exe next to the scripts, install the WDK, or re-run the installer with -DevconPath.'
                                    Write-Log $message
                                    Write-Status $id $mode $false $currentService $message
                                } else {
                                    $out = (& $devcon update $inf $hardwareId 2>&1 | Out-String)
                                    $exitCode = $LASTEXITCODE
                                    Write-Log ("devcon exit=$exitCode for $mode; " + (($out -replace '\s+', ' ').Trim()))
                                    $success = $false
                                    $service = $currentService
                                    for ($i = 0; $i -lt 40; $i++) {
                                        Start-Sleep -Milliseconds 250
                                        $dev2 = Get-TargetDevice
                                        if ($dev2) { $service = [string]$dev2.Service }
                                        if ($service -ieq $targetService) { $success = $true; break }
                                    }
                                    if (-not $success) {
                                        Write-Log ("Retrying $mode (service=$service)")
                                        $out = (& $devcon update $inf $hardwareId 2>&1 | Out-String)
                                        $exitCode = $LASTEXITCODE
                                        Write-Log ("devcon retry exit=$exitCode; " + (($out -replace '\s+', ' ').Trim()))
                                        for ($i = 0; $i -lt 40; $i++) {
                                            Start-Sleep -Milliseconds 250
                                            $dev2 = Get-TargetDevice
                                            if ($dev2) { $service = [string]$dev2.Service }
                                            if ($service -ieq $targetService) { $success = $true; break }
                                        }
                                    }
                                    $message = if ($success) { 'switched' } else { 'switch failed; current service=' + $service }
                                    Write-Log ("Result $mode id=$id success=$success service=$service")
                                    Write-Status $id $mode $success $service $message
                                }
                            }
                        }
                    } else {
                        Write-Log ("Unknown mode: $mode")
                    }
                }
            }
        }
    } catch {
        Write-Log ('Loop error: ' + $_.Exception.Message)
    }
    Start-Sleep -Milliseconds 250
}
