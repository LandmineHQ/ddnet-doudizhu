# Single-run probe for the solo input driver.
#
# Everything happens inside one process lifetime on purpose: this harness is
# launched from a command session that reclaims child processes when it ends, so
# a server started in one call and probed in the next would already be gone.
#
# What it measures: whether `sv_ddz_test_input` now reaches its jump-confirm
# frame while `sv_ddz_bots` holds the other two seats. Before the driver fix the
# step counter was cleared whenever a bot held the turn, so `input confirm` stayed
# at 0. It also counts any rejected action, which would mean a resumed sequence
# replayed an illegal selection.
param(
    [int]$RunSeconds = 75,
    [string]$LogName = 'server-solo.log'
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$M1 = Join-Path $Root 'bohrium\doudizhu_m1'
$ServerExe = Join-Path $Root 'build\DDNet-Server.exe'
$ClientExe = Join-Path $Root 'build-client\DDNet.exe'
$Cfg = Join-Path $M1 'server_solo.cfg'
$Log = Join-Path $M1 $LogName
$RunDir = Join-Path $M1 'run-a'

foreach ($p in @($ServerExe, $ClientExe, $Cfg)) {
    if (-not (Test-Path $p)) { throw "missing $p" }
}

if (Test-Path $Log) { Remove-Item -LiteralPath $Log -Force }

$out = Join-Path $M1 'solo-probe-stdout.txt'
$err = Join-Path $M1 'solo-probe-stderr.txt'
$server = Start-Process -FilePath $ServerExe `
    -ArgumentList @('-f', $Cfg, '"sv_ddz_test_input 1"') `
    -WorkingDirectory $Root -PassThru -ErrorAction Stop `
    -RedirectStandardOutput $out -RedirectStandardError $err
Write-Host "server pid=$($server.Id)"

$ready = $false
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 500
    if ((Test-Path $Log) -and (Select-String -Path $Log -Pattern 'controller initialized' -Quiet)) {
        $ready = $true
        break
    }
}
if (-not $ready) {
    Write-Host 'ABORT: server never logged "controller initialized"'
    if (Test-Path $err) { Get-Content $err | Select-Object -Last 20 }
    if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force }
    exit 1
}
Write-Host 'server: controller initialized'

$clientOut = Join-Path $RunDir 'client-a-probe-stdout.txt'
$clientErr = Join-Path $RunDir 'client-a-probe-stderr.txt'
$client = Start-Process -FilePath $ClientExe -WorkingDirectory $RunDir -PassThru -ErrorAction Stop `
    -RedirectStandardOutput $clientOut -RedirectStandardError $clientErr
Write-Host "client pid=$($client.Id)"

# The client now starts in the resource room. It has to reach the lobby before the
# table is even visible, and the whole reveal takes RESOURCE_SKIN_COUNT * 2 ticks of
# reveal plus one flight of 8 ticks, i.e. (76 * 2 + 8) / 50 = 3.2 s. The wait below
# therefore looks for the flow change into the lobby rather than for a seat.
$flowDeadline = (Get-Date).AddSeconds(40)
$loaded = $false
$inLobby = $false
while ((Get-Date) -lt $flowDeadline) {
    Start-Sleep -Milliseconds 500
    if (-not $loaded -and (Select-String -Path $Log -Pattern 'resource load done' -Quiet)) { $loaded = $true }
    if (Select-String -Path $Log -Pattern 'flow change; client_id=\d+ flow=\d+ region=lobby' -Quiet) { $inLobby = $true; break }
}
Write-Host "resource loaded=$loaded lobby=$inLobby"

$seatDeadline = (Get-Date).AddSeconds(40)
$seated = $false
while ((Get-Date) -lt $seatDeadline) {
    Start-Sleep -Milliseconds 500
    if (Select-String -Path $Log -Pattern 'seat assigned' -Quiet) { $seated = $true; break }
}
Write-Host "seated=$seated"

Start-Sleep -Seconds $RunSeconds

if (-not $client.HasExited) { Stop-Process -Id $client.Id -Force -ErrorAction SilentlyContinue }
if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force -ErrorAction SilentlyContinue }
Start-Sleep -Seconds 2

$lines = Get-Content -LiteralPath $Log
function Count-Match([string]$Pattern) {
    return ($lines | Select-String -Pattern $Pattern | Measure-Object).Count
}

$report = [ordered]@{
    'resource room'  = Count-Match 'resource room enter'
    'resource load'  = Count-Match 'resource load done'
    'to lobby'       = Count-Match 'region=lobby'
    'seat assigned'  = Count-Match 'seat assigned'
    'bot seated'     = Count-Match 'bot seated'
    'bot action'     = Count-Match 'bot action;'
    'bot rejected'   = Count-Match 'bot action rejected'
    'input step'     = Count-Match 'input step='
    'input confirm'  = Count-Match 'input confirm'
    'resume dropped' = Count-Match 'input resume dropped'
    'rejected'       = Count-Match 'rejected'
    'unplayable'     = Count-Match 'selected cards cannot be played'
    'unexpected name'= Count-Match 'unexpected name'
    'invalid header' = Count-Match 'invalid header'
    'failed to load' = Count-Match 'failed to load map'
}

Write-Host '--- counters ---'
foreach ($key in $report.Keys) { Write-Host ("{0,-16} {1}" -f $key, $report[$key]) }

Write-Host '--- first confirm lines ---'
$lines | Select-String -Pattern 'input confirm' | Select-Object -First 3 | ForEach-Object { Write-Host $_.Line }
Write-Host '--- resume dropped lines ---'
$lines | Select-String -Pattern 'input resume dropped' | Select-Object -First 3 | ForEach-Object { Write-Host $_.Line }
