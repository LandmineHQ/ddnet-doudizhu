# Single run flow probe for the three region Dou Dizhu build.
#
# Starts one DDNet-Server and up to two real DDNet clients, each client in its own
# working directory with its own storage.cfg so they do not share settings or
# screenshots, lets them walk the flow (resource room -> LOAD -> lobby -> JOIN /
# SPECTATE) and then collects the projection dumps and the log counters of that one
# run. `-ClientCount` selects how many are started.
#
# Everything happens inside one process lifetime on purpose: this harness is launched
# from a command session that reclaims child processes when it ends, so a server
# started in one call and probed in the next would already be gone.
#
# The clients are unmodified builds. They render on whatever desktop the session has;
# nothing here reads client pixels, and a client that cannot open a window still
# connects, so the server side evidence is collected either way. Client pixel
# rendering and mouse feel stay unverified by this script.
#
# Usage:
#   pwsh -File tools/doudizhu/run_flow_probe.ps1 -RunSeconds 90
param(
    [int]$RunSeconds = 90,
    [string]$RunName = '',
    [string]$BaseConfig = '',
    [ValidateRange(0, 2)][int]$ClientCount = 2
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$M2 = Join-Path $Root 'bohrium\doudizhu_m2'
$ServerExe = Join-Path $Root 'build\DDNet-Server.exe'
$ClientExe = Join-Path $Root 'build-client\DDNet.exe'
if (-not $BaseConfig) { $BaseConfig = Join-Path $M2 'server_regions.cfg' }
elseif (-not [System.IO.Path]::IsPathRooted($BaseConfig)) { $BaseConfig = Join-Path $Root $BaseConfig }

if (-not $RunName) { $RunName = Get-Date -Format 'yyyyMMdd-HHmmss' }
$RunDir = Join-Path $M2 (Join-Path 'runs' $RunName)

foreach ($p in @($ServerExe, $ClientExe, $BaseConfig)) {
    if (-not (Test-Path $p)) { throw "missing $p" }
}
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$Log = Join-Path $RunDir 'server.log'

function Write-Utf8([string]$Path, [string]$Text) {
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    # UTF-8 without BOM: the client and server cfg parsers do not expect a BOM.
    [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

# Run specific server config: the shared file with the dump and log paths pointed at
# this run, so a later run can never be mistaken for this one.
$cfg = Get-Content -LiteralPath $BaseConfig -Encoding utf8 -Raw
$cfg = $cfg -replace '(?m)^sv_ddz_test_projection_dir .*$', "sv_ddz_test_projection_dir `"$($RunDir.Replace('\', '/'))`""
$cfg = $cfg -replace '(?m)^logfile .*$', "logfile `"$($Log.Replace('\', '/'))`""
$RunCfg = Join-Path $RunDir 'server.cfg'
Write-Utf8 $RunCfg $cfg

# Two isolated client run directories. storage.cfg is prepended to the data path so
# each client writes its own settings, screenshots and logs.
#
# The connection itself comes from user/autoexec_client.cfg: `ui_server_address` only
# fills the server browser input field and never connects, while the console runs
# autoexec_client.cfg from the storage paths at startup, so a `connect` line there is
# what actually joins the server. That is the mechanism the M1 driver used.
function New-ClientRun([string]$Name) {
    $dir = Join-Path $RunDir $Name
    New-Item -ItemType Directory -Force -Path (Join-Path $dir 'user') | Out-Null
    $storage = @(
        "add_path $($dir.Replace('\', '/'))/user",
        "add_path $($Root.Replace('\', '/'))/build-client/data",
        "add_path $($Root.Replace('\', '/'))/build-client"
    ) -join "`r`n"
    Write-Utf8 (Join-Path $dir 'storage.cfg') ($storage + "`r`n")
    $settings = @(
        'ui_server_address "127.0.0.1:8303"',
        "player_name `"$Name`"",
        'cl_show_welcome 0',
        'cl_show_eye 0',
        'cl_reconnect_full 0',
        'cl_reconnect_timeout 5'
    ) -join "`r`n"
    Write-Utf8 (Join-Path $dir 'user\settings_ddnet.cfg') ($settings + "`r`n")
    $autoexec = @(
        "player_name `"$Name`"",
        'gfx_fullscreen 0',
        'gfx_vsync 0',
        'snd_enable 0',
        'cl_show_welcome 0',
        'connect 127.0.0.1:8303'
    ) -join "`r`n"
    Write-Utf8 (Join-Path $dir 'user\autoexec_client.cfg') ($autoexec + "`r`n")
    return $dir
}

$clientA = New-ClientRun 'client-a'
$clientB = $null
if ($ClientCount -ge 2) { $clientB = New-ClientRun 'client-b' }

function Wait-ClientConnected([string]$Stdout, [int]$Seconds) {
    $deadline = (Get-Date).AddSeconds($Seconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 500
        if ((Test-Path $Stdout) -and (Select-String -LiteralPath $Stdout -Pattern 'connected, sending info' -Quiet -Encoding utf8)) {
            return $true
        }
    }
    return $false
}

function Wait-Log([string]$Pattern, [int]$Seconds) {
    $deadline = (Get-Date).AddSeconds($Seconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 400
        if ((Test-Path $Log) -and (Select-String -LiteralPath $Log -Pattern $Pattern -Quiet -Encoding utf8)) {
            return $true
        }
    }
    return $false
}

$server = $null
$procA = $null
$procB = $null
$exitCode = 0
try {
    $server = Start-Process -FilePath $ServerExe -ArgumentList @('-f', $RunCfg) `
        -WorkingDirectory $Root -PassThru -ErrorAction Stop `
        -RedirectStandardOutput (Join-Path $RunDir 'server-stdout.txt') `
        -RedirectStandardError (Join-Path $RunDir 'server-stderr.txt')
    Write-Host "server pid=$($server.Id) run=$RunDir"

    if (-not (Wait-Log 'controller initialized' 30)) {
        Write-Host 'ABORT: server never logged "controller initialized"'
        $err = Join-Path $RunDir 'server-stderr.txt'
        if (Test-Path $err) { Get-Content -LiteralPath $err -Encoding utf8 | Select-Object -Last 20 }
        $exitCode = 1
        throw 'server did not initialise'
    }
    Write-Host 'server: controller initialized'

    $procA = Start-Process -FilePath $ClientExe -WorkingDirectory $clientA -PassThru -ErrorAction Stop `
        -RedirectStandardOutput (Join-Path $clientA 'stdout.txt') `
        -RedirectStandardError (Join-Path $clientA 'stderr.txt')
    Write-Host "client A pid=$($procA.Id)"
    $connectedA = Wait-ClientConnected (Join-Path $clientA 'stdout.txt') 40
    Write-Host "client A connected=$connectedA"

    $connectedB = $false
    if ($null -ne $clientB) {
        Start-Sleep -Seconds 3
        $procB = Start-Process -FilePath $ClientExe -WorkingDirectory $clientB -PassThru -ErrorAction Stop `
            -RedirectStandardOutput (Join-Path $clientB 'stdout.txt') `
            -RedirectStandardError (Join-Path $clientB 'stderr.txt')
        Write-Host "client B pid=$($procB.Id)"
        $connectedB = Wait-ClientConnected (Join-Path $clientB 'stdout.txt') 40
        Write-Host "client B connected=$connectedB"
    }

    # The server's own driver owns seat 0 for the input path and seats 1 and 2 for the
    # bot path in this configuration, so the two real clients exercise the resource
    # room and the lobby, and whichever of them is refused a seat becomes the
    # spectator. Nothing here clicks for them.
    $loaded = Wait-Log 'resource load done' 40
    Write-Host "resource load done=$loaded"
    $inLobby = Wait-Log 'flow change; client_id=\d+ flow=\d+ region=lobby' 20
    Write-Host "lobby entered=$inLobby"

    Start-Sleep -Seconds $RunSeconds
}
catch {
    if ($exitCode -eq 0) { $exitCode = 1 }
    Write-Host "probe error: $_"
}
finally {
    # Only the processes this script started. A blanket Get-Process -Name DDNet would
    # also kill a server the user runs by hand.
    foreach ($proc in @($procB, $procA, $server)) {
        if ($null -ne $proc) {
            try {
                if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
            }
            catch { }
        }
    }
    Start-Sleep -Seconds 2

    if (Test-Path $Log) {
        $lines = Get-Content -LiteralPath $Log -Encoding utf8
        function Count-Match([string]$Pattern) {
            return ($lines | Select-String -Pattern $Pattern | Measure-Object).Count
        }
        $report = [ordered]@{
            'client A connected'  = if (Test-Path (Join-Path $RunDir 'client-a\stdout.txt')) { (Select-String -LiteralPath (Join-Path $RunDir 'client-a\stdout.txt') -Pattern 'connected, sending info' -Quiet -Encoding utf8) } else { $false }
            'client B connected'  = if (Test-Path (Join-Path $RunDir 'client-b\stdout.txt')) { (Select-String -LiteralPath (Join-Path $RunDir 'client-b\stdout.txt') -Pattern 'connected, sending info' -Quiet -Encoding utf8) } else { $false }
            'resource room enter' = Count-Match 'resource room enter'
            'resource load start' = Count-Match 'resource load start'
            'resource load done'  = Count-Match 'resource load done'
            'to lobby'            = Count-Match 'region=lobby'
            'seat assigned'       = Count-Match 'seat assigned'
            'seat handoff'        = Count-Match 'seat handoff'
            'seat released'       = Count-Match 'seat released'
            'spectator leave'     = Count-Match 'spectator leave'
            'join refused'        = Count-Match 'join refused'
            'hand finished'       = Count-Match 'hand finished'
            'bot action'          = Count-Match 'bot action;'
            'bot think 50'        = Count-Match 'think_ticks=50'
            'bot rejected'        = Count-Match 'bot action rejected'
            'chat queued'         = Count-Match 'chat queued;'
            'chat delivered'      = Count-Match 'chat delivered;'
            'chat dropped'        = Count-Match 'chat dropped;'
            'unexpected name'     = Count-Match 'unexpected name'
            'invalid header'      = Count-Match 'invalid header'
            'failed to load'      = Count-Match 'failed to load'
        }
        Write-Host '--- counters ---'
        foreach ($key in $report.Keys) { Write-Host ("{0,-22} {1}" -f $key, $report[$key]) }

        $dumps = Get-ChildItem -LiteralPath $RunDir -Filter 'projection-*.csv' -File |
            Where-Object { $_.Name -notmatch '-t\d+-step' } |
            Sort-Object Name
        Write-Host '--- projection dumps ---'
        if (-not $dumps) {
            Write-Host '(none)'
        }
        else {
            foreach ($dump in $dumps) { Write-Host ("{0,-44} {1,8} bytes" -f $dump.Name, $dump.Length) }
        }

        Write-Host '--- key log lines ---'
        $lines | Select-String -Pattern 'resource room enter|resource load (start|done)|flow change|seat assigned|seat handoff|seat released|spectator leave|join refused|hand finished|lobby auto start' |
            Select-Object -First 40 | ForEach-Object { Write-Host $_.Line }

        # Connection evidence lives in the client's own stdout, not in the server log:
        # the server only shows what a connected client caused.
        Write-Host '--- client connection ---'
        foreach ($name in @('client-a', 'client-b')) {
            $stdout = Join-Path $RunDir (Join-Path $name 'stdout.txt')
            if (-not (Test-Path $stdout)) { continue }
            $hits = Select-String -LiteralPath $stdout -Pattern 'connecting to|connected, sending info|disconnect' -Encoding utf8
            if ($hits) {
                foreach ($hit in $hits) { Write-Host ("{0}: {1}" -f $name, $hit.Line) }
            }
            else {
                Write-Host "${name}: no connect line"
            }
        }
    }
    else {
        Write-Host 'no server log was written'
    }
}

# The checker is a separate process so its exit code stays meaningful.
$checkExit = 0
Push-Location $Root
try {
    python tools/doudizhu/check_projection.py --dir $RunDir --stage auto
    $checkExit = $LASTEXITCODE
}
finally {
    Pop-Location
}
Write-Host "checker exit=$checkExit"
if ($exitCode -eq 0 -and $checkExit -ne 0) { $exitCode = $checkExit }
exit $exitCode
