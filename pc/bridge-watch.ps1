# bridge-watch.ps1 - supervised PC observer entry for the bridge-watch task.
# Run after baseline init: python bridge_watch.py <bridge root> init
param([string]$Root = '', [string]$Python = '')
$ErrorActionPreference = 'Stop'
if (-not $Root) { $Root = Join-Path $PSScriptRoot 'muse-bridge' }
$watch = Join-Path $PSScriptRoot 'bridge_watch.py'
if (-not (Test-Path -LiteralPath (Join-Path $Root 'observer\baseline.json'))) {
    Write-Output 'bridge-watch: observer baseline missing; run bridge_watch.py <bridge root> init first'
    exit 3
}
if (-not $Python) {
    $candidate = Join-Path $PSScriptRoot 'mailbox\.venv\Scripts\pythonw.exe'
    if (Test-Path -LiteralPath $candidate) { $Python = $candidate }
    else {
        $cmd = Get-Command pythonw.exe -ErrorAction SilentlyContinue
        if (-not $cmd) { $cmd = Get-Command python.exe -ErrorAction Stop }
        $Python = $cmd.Source
    }
}
$argLine = '"' + $watch + '" "' + $Root + '" supervise'
$p = Start-Process -FilePath $Python -ArgumentList $argLine -PassThru -WindowStyle Hidden
$p.WaitForExit()
exit $p.ExitCode
