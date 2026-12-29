param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('ASIO', 'PCM')]
    [string]$Mode
)

$ErrorActionPreference = 'Stop'

$public = Join-Path $env:PUBLIC 'MoonRiver3Switch'
if (-not (Test-Path -LiteralPath $public)) {
    New-Item -ItemType Directory -Path $public -Force | Out-Null
}
$requestPath = Join-Path $public 'request.txt'
$statusPath = Join-Path $public 'status.txt'

function Show-Failure([string]$Message) {
    try {
        Add-Type -AssemblyName System.Windows.Forms
        [System.Windows.Forms.MessageBox]::Show(
            "Audio mode switch failed.`n`n$Message`n`nClose Apple Music and AMPLibraryAgent, then try again.",
            'MoonRiver 3 audio mode',
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Warning) | Out-Null
    } catch {
    }
}

$id = [Guid]::NewGuid().ToString('N')
$tmp = Join-Path $public 'request.tmp'
$deadline = (Get-Date).AddSeconds(30)

try {
    Set-Content -LiteralPath $tmp -Value ($id + '|' + $Mode) -Encoding ASCII
    Move-Item -LiteralPath $tmp -Destination $requestPath -Force

    while ((Get-Date) -lt $deadline) {
        if (Test-Path -LiteralPath $statusPath) {
            $text = [string](Get-Content -LiteralPath $statusPath -Raw -ErrorAction SilentlyContinue)
            if ($text -and $text -match ('(?m)^id=' + [regex]::Escape($id) + '\s*$')) {
                if ($text -match '(?m)^success=1\s*$') {
                    exit 0
                }

                $message = 'Mode switch failed.'
                $line = ($text -split "`r?`n" | Where-Object { $_ -like 'message=*' } | Select-Object -First 1)
                if ($line) { $message = $line.Substring(8) }
                Show-Failure $message
                exit 1
            }
        }
        Start-Sleep -Milliseconds 200
    }

    Show-Failure 'Timed out waiting for the privileged switch helper. Check that the MoonRiver3SwitchHelper task is running.'
    exit 1
} catch {
    Show-Failure $_.Exception.Message
    exit 1
}
