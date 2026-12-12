# Isolate the one step that used to be unreachable: the client Start-Process.
#
# The previous failure never got here, so the question "does the client even
# start" has never been answered. This probe answers only that, without the
# server, without input injection and without screenshots: launch the client,
# wait, report whether the process is alive and whether it has a main window.
#
# A live process with a window proves the launch path. It does not prove the
# window is visible on the interactive desktop, which the caller can see and
# this probe cannot.
param(
    [string]$Label = 'a',
    [int]$WaitSeconds = 12
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$M1 = Join-Path $Root 'bohrium\doudizhu_m1'
$ClientExe = Join-Path $Root 'build-client\DDNet.exe'
$RunDir = Join-Path $M1 "run-$Label"

foreach ($p in @($ClientExe, $RunDir)) {
    if (-not (Test-Path $p)) { throw "missing $p" }
}

$out = Join-Path $RunDir "client-$Label-launchprobe-stdout.txt"
$err = Join-Path $RunDir "client-$Label-launchprobe-stderr.txt"

Write-Host "ClientExe=$ClientExe"
Write-Host "RunDir=$RunDir"

try {
    $proc = Start-Process -FilePath $ClientExe -WorkingDirectory $RunDir `
        -RedirectStandardOutput $out -RedirectStandardError $err -PassThru -ErrorAction Stop
} catch {
    Write-Host "LAUNCH FAILED: $($_.Exception.GetType().FullName)"
    Write-Host "  message: $($_.Exception.Message)"
    if (Test-Path $err) { Get-Content $err | Select-Object -Last 20 }
    exit 1
}

Write-Host "launched pid=$($proc.Id)"

Start-Sleep -Seconds $WaitSeconds
$proc.Refresh()

if ($proc.HasExited) {
    Write-Host "EXITED code=$($proc.ExitCode)"
    Write-Host '--- stderr ---'
    if (Test-Path $err) { Get-Content $err | Select-Object -Last 30 }
    Write-Host '--- stdout tail ---'
    if (Test-Path $out) { Get-Content $out | Select-Object -Last 30 }
    exit 2
}

Write-Host "ALIVE"
Write-Host ("MainWindowHandle=0x{0:X}" -f $proc.MainWindowHandle)
Write-Host "MainWindowTitle='$($proc.MainWindowTitle)'"
Write-Host '--- stdout tail ---'
if (Test-Path $out) { Get-Content $out | Select-Object -Last 20 }

# Leave it running so the caller can look at it, then report how to stop it.
Write-Host "STOP WITH: Stop-Process -Id $($proc.Id) -Force"
