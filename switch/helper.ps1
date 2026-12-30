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
$amIniPath = [string]$config.AmExclusiveIni
if ($amIniPath) {
    if (-not [IO.Path]::IsPathRooted($amIniPath)) {
        $amIniPath = Join-Path $root $amIniPath
    }
} else {
    $amIniPath = Join-Path $env:PUBLIC 'AMExclusive\am-exclusive.ini'
}

function Write-Log([string]$Text) {
    try {
        $line = '{0} {1}' -f (Get-Date).ToString('yyyy-MM-dd HH:mm:ss.fff'), $Text
        Add-Content -LiteralPath $logPath -Value $line -Encoding ASCII
    } catch {
    }
}

function Get-AmExclusiveOutputDevice {
    if (-not (Test-Path -LiteralPath $amIniPath -PathType Leaf)) { return $null }
    $text = [IO.File]::ReadAllText($amIniPath, [Text.Encoding]::ASCII)
    $match = [regex]::Match($text, '(?im)^\s*output_device\s*=\s*(.*?)\s*$')
    if (-not $match.Success) { return '' }
    return $match.Groups[1].Value.Trim()
}

function Set-AmExclusiveOutputDevice([string]$Value) {
    $text = [IO.File]::ReadAllText($amIniPath, [Text.Encoding]::ASCII)
    $pattern = '(?im)^\s*output_device\s*=\s*.*$'
    if ([regex]::IsMatch($text, $pattern)) {
        $evaluator = [System.Text.RegularExpressions.MatchEvaluator] {
            param($current)
            'output_device=' + $Value
        }
        $text = [regex]::Replace($text, $pattern, $evaluator)
    } else {
        if ($text -notmatch '(?im)^\s*\[mod\]\s*$') {
            throw 'AMExclusive INI has no [mod] section'
        }
        if ($text -notmatch '\r?\n$') { $text += "`r`n" }
        $text += 'output_device=' + $Value + "`r`n"
    }
    [IO.File]::WriteAllText($amIniPath, $text, [Text.Encoding]::ASCII)
    $check = Get-AmExclusiveOutputDevice
    if ($check -ne $Value) {
        throw ('AMExclusive output_device verification failed: ' + $check)
    }
}

function Read-SavedAmExclusiveOutput([string]$Mode) {
    $path = Join-Path $root ('am-exclusive-' + $Mode + '.txt')
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return '' }
    try {
        return ([IO.File]::ReadAllText($path, [Text.Encoding]::ASCII)).Trim()
    } catch {
        return ''
    }
}

function Save-SavedAmExclusiveOutput([string]$Mode, [string]$Value) {
    try {
        $path = Join-Path $root ('am-exclusive-' + $Mode + '.txt')
        [IO.File]::WriteAllText($path, $Value, [Text.Encoding]::ASCII)
    } catch {
        Write-Log ('Could not remember AMExclusive ' + $Mode + ' output device: ' + $_.Exception.Message)
    }
}

function Find-MatchingAsioOutputDevice {
    try {
        $drivers = @(Get-ChildItem -LiteralPath 'HKLM:\SOFTWARE\ASIO' -ErrorAction SilentlyContinue |
            ForEach-Object { Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue } |
            Where-Object { $_.CLSID })
        if ($drivers.Count -eq 1) {
            return 'asio:' + [string]$drivers[0].CLSID + '/0/1'
        }
        $matching = $drivers |
            Where-Object { [string]$_.Description -match 'MOONRIVER' } |
            Select-Object -First 1
        if ($matching) {
            return 'asio:' + [string]$matching.CLSID + '/0/1'
        }
    } catch {
        Write-Log ('ASIO output device detection failed: ' + $_.Exception.Message)
    }
    return ''
}

function Find-MatchingPcmOutputDevice {
    # The MMDevices property below carries the endpoint's hardware IDs. Match
    # the configured audio-function hardware ID and prefer an active endpoint.
    $renderRoot = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render'
    $fallback = ''
    try {
        foreach ($endpoint in Get-ChildItem -LiteralPath $renderRoot -ErrorAction SilentlyContinue) {
            $properties = Get-ItemProperty -LiteralPath (Join-Path $endpoint.PSPath 'Properties') -ErrorAction SilentlyContinue
            if (-not $properties) { continue }
            $matched = $false
            foreach ($property in $properties.PSObject.Properties) {
                if ($property.Name -notlike '{9dad2fed-3c19-4cde-b3c9-1bd56be25698}*') { continue }
                foreach ($value in @($property.Value)) {
                    if ([string]$value -like ($hardwareId + '*')) { $matched = $true; break }
                }
                if ($matched) { break }
            }
            if (-not $matched) { continue }
            $endpointId = '{0.0.0.00000000}.' + $endpoint.PSChildName
            $state = (Get-ItemProperty -LiteralPath $endpoint.PSPath -ErrorAction SilentlyContinue).DeviceState
            if ($state -eq 1) { return $endpointId }
            if (-not $fallback) { $fallback = $endpointId }
        }
    } catch {
        Write-Log ('WASAPI output device detection failed: ' + $_.Exception.Message)
    }
    return $fallback
}

function Sync-AmExclusiveOutputDevice([string]$Mode) {
    if (-not (Test-Path -LiteralPath $amIniPath -PathType Leaf)) { return '' }
    try {
        $current = Get-AmExclusiveOutputDevice
        if ($null -eq $current) { $current = '' }
        $wantAsio = $Mode -eq 'ASIO'
        $currentIsAsio = $current -match '^asio:'
        $target = ''

        if ($current -and ($wantAsio -eq $currentIsAsio)) {
            $target = $current
        } else {
            $target = Read-SavedAmExclusiveOutput $Mode
            if (-not $target) {
                if ($wantAsio) {
                    $target = [string]$config.AsioOutputDevice
                    if (-not $target) { $target = Find-MatchingAsioOutputDevice }
                } else {
                    $target = [string]$config.PcmOutputDevice
                    if (-not $target) { $target = Find-MatchingPcmOutputDevice }
                }
            }
        }

        if ($current -and ($wantAsio -ne $currentIsAsio)) {
            $otherMode = if ($wantAsio) { 'PCM' } else { 'ASIO' }
            Save-SavedAmExclusiveOutput $otherMode $current
        }
        if (-not $target) {
            Write-Log ('AMExclusive ' + $Mode + ' output device could not be determined; config unchanged')
            return ($Mode + ' output device not found')
        }

        Save-SavedAmExclusiveOutput $Mode $target
        if ($current -ne $target) {
            Set-AmExclusiveOutputDevice $target
            Write-Log ('AMExclusive output_device set for ' + $Mode + ': ' + $target)
        }
        return ''
    } catch {
        Write-Log ('AMExclusive output_device sync failed: ' + $_.Exception.Message)
        return $_.Exception.Message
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
                                $syncMessage = Sync-AmExclusiveOutputDevice $mode
                                $alreadyMessage = if ($syncMessage) {
                                    'already active; AMExclusive: ' + $syncMessage
                                } else {
                                    'already active'
                                }
                                Write-Status $id $mode $true $currentService $alreadyMessage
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
                                    if ($success) {
                                        $syncMessage = Sync-AmExclusiveOutputDevice $mode
                                        if ($syncMessage) {
                                            $message = 'switched; AMExclusive: ' + $syncMessage
                                        }
                                    }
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
