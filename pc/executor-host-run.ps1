# executor-host-run.ps1 - start the executor host (target of the scheduled
# task "executor-host", launched through launcher.exe: no console window).
# The python interpreter can be pinned in muselink.json -> executor.python.
. (Join-Path $PSScriptRoot 'muselink-common.ps1')
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$env:AGENT_DESKTOP_HOME = Get-MLAgentDesktopHome
$engine = $env:MUSELINK_EXECUTOR_ENGINE
if (-not $engine) { $engine = Get-MLSetting 'executor' 'engine' 'native' }
if ($engine -ne 'python') {
    $toolDir = Get-MLDir
    $checkout = Split-Path -Parent $toolDir
    $candidates = @(
        (Get-MLPath 'executor-host.exe'),
        (Join-Path $checkout 'core\build\Release\executor-host.exe'),
        (Join-Path $checkout 'core\build\executor-host.exe')
    )
    foreach ($exe in $candidates) {
        if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { continue }
        & $exe --tool-dir $toolDir
        # Windows may reject an image or one of its DLLs before main runs.
        if ($LASTEXITCODE -in @(-1073741515, -1073741701, -1073741511)) { continue }
        exit $LASTEXITCODE
    }
}
$py = Get-MLSetting 'executor' 'python' 'python'
& $py (Get-MLPath 'executor-host.py')
exit $LASTEXITCODE
