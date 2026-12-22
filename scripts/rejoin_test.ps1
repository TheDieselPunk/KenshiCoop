<#
.SYNOPSIS
  Rejoin proof: a joiner that connects after a broken connect-push still gets the
  world, and a joiner that stays in the game follows a host that restarted.

.DESCRIPTION
  One session on one PC, three steps:
    1. The host loads a save while the first join's bake is still being written
       (KENSHICOOP_TEST_LOAD_IN_BAKE). The join must still get into the game.
    2. The join is closed and started again. The host must bake again and send it
       the world ("[boot] GO->join"), not wait on the bake that never settled.
    3. The host is closed and started again while the join keeps playing. Its load
       orders count from 1 again; the join must reload into the new world.
  Needs the Harness build in both installs. It only closes games it started.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\rejoin_test.ps1
#>
[CmdletBinding()]
param(
    [string]$Save = "sync",
    [int]$Port = 27800,
    [string]$HostDir = $(if ($env:KENSHICOOP_HOST_DIR) { $env:KENSHICOOP_HOST_DIR } else { "C:\Program Files (x86)\Steam\steamapps\common\Kenshi" }),
    [string]$JoinDir = "$env:USERPROFILE\Kenshi-Join",
    [string]$OutDir = "",
    [int]$StepTimeoutSec = 120
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot  = Split-Path -Parent $scriptDir
Import-Module (Join-Path $scriptDir "CoopHarness.psm1") -Force
if ($OutDir -eq "") {
    $OutDir = Join-Path $repoRoot ("tools\test-runs\rejoin_" + (Get-Date -Format "yyyyMMdd_HHmmss"))
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$started = @()
$failed  = 0

function Start-Game {
    param([string]$Mode, [string]$Log, [string]$LoadInBake = "")
    $dir = if ($Mode -eq "host") { $HostDir } else { $JoinDir }
    [void](Set-CoopDiagEnv -Entry $null)
    $env:KENSHICOOP_MODE = $Mode; $env:KENSHICOOP_TRANSPORT = "udp"; $env:KENSHICOOP_STEAM_PEER = "0"
    $env:KENSHICOOP_PORT = "$Port"; $env:KENSHICOOP_IP = "127.0.0.1"; $env:KENSHICOOP_SAVE = $Save
    $env:KENSHICOOP_SCENARIO = ""; $env:KENSHICOOP_SETUP = ""; $env:KENSHICOOP_TEST_SECONDS = "900"
    $env:KENSHICOOP_NO_FOCUS = "1"; $env:KENSHICOOP_FORCE_STREAM = ""; $env:KENSHICOOP_LOG = $Log
    $env:KENSHICOOP_TEST_LOAD_IN_BAKE = $LoadInBake
    $out = & (Join-Path $scriptDir "start_kenshi.ps1") -ExePath (Join-Path $dir "kenshi_x64.exe") -WorkDir $dir -NoActivate 6>&1
    $m = $out | Select-String "GAMEPID=(\d+)" | Select-Object -First 1
    if (-not $m) { throw "$Mode did not get past the launcher" }
    $id = [int]$m.Matches[0].Groups[1].Value
    $script:started += $id
    return $id
}
function Stop-Game {
    param([int]$Id)
    Stop-Process -Id $Id -Force -ErrorAction SilentlyContinue
    try { Wait-Process -Id $Id -Timeout 20 -ErrorAction Stop } catch {}
}
function Get-Hits { param([string]$Log, [string]$Pattern)
    if (-not (Test-Path $Log)) { return 0 }
    return @(Select-String -Path $Log -Pattern $Pattern).Count
}
# PASS once the pattern has shown up MORE than $Above times.
function Check { param([string]$What, [string]$Log, [string]$Pattern, [int]$Above = 0)
    $until = (Get-Date).AddSeconds($StepTimeoutSec)
    while ((Get-Date) -lt $until) {
        if ((Get-Hits $Log $Pattern) -gt $Above) { Write-Host "  PASS $What"; return }
        Start-Sleep -Milliseconds 500
    }
    Write-Host "  FAIL $What (no new '$Pattern' in $(Split-Path -Leaf $Log))"
    $script:failed++
}

Write-Host "== KenshiCoop REJOIN test ==  out dir: $OutDir"
[void](Stop-CoopKenshi -Under $HostDir, $JoinDir)
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $scriptDir "deploy_saves.ps1") -Save $Save -As $Save
if ($LASTEXITCODE -ne 0) { throw "deploy_saves.ps1 failed ($LASTEXITCODE)" }
$host1 = Join-Path $OutDir "host1.log"; $host2 = Join-Path $OutDir "host2.log"
$join1 = Join-Path $OutDir "join1.log"; $join2 = Join-Path $OutDir "join2.log"

try {
    Write-Host "Step 1: the host loads during the first join's bake"
    $hostId = Start-Game "host" $host1 "1"
    Check "host is in the game"            $host1 "gameplay started"
    $joinId = Start-Game "join" $join1
    Check "the load interrupted the bake"  $host1 "\[boot\] TEST: loading during the bake"
    Check "host sent its load order"       $host1 "\[load\] GO->join"
    Check "first join is in the game"      $join1 "gameplay started"

    Write-Host "Step 2: the join leaves and comes back"
    Stop-Game $joinId
    Check "host saw it leave"              $host1 "handshake: peer left id="
    $boots = Get-Hits $host1 "\[boot\] GO->join"
    $joinId = Start-Game "join" $join2
    Check "host baked and sent the world"  $host1 "\[boot\] GO->join" $boots
    Check "second join is in the game"     $join2 "gameplay started"

    Write-Host "Step 3: the host restarts, the join keeps playing"
    Start-Sleep -Seconds 10 # let the join finish any load that is still running
    $reloads = Get-Hits $join2 "\[load\] WORLD-RELOAD"
    Stop-Game $hostId
    Check "join lost the host"             $join2 "handshake: peer left id="
    $hostId = Start-Game "host" $host2
    Check "restarted host sent the world"  $host2 "\[boot\] GO->join id=1 "
    Check "join reloaded into it"          $join2 "\[load\] WORLD-RELOAD" $reloads
} catch {
    Write-Host "  FAIL $($_.Exception.Message)"
    $failed++
} finally {
    foreach ($id in $started) { Stop-Game $id }
    $env:KENSHICOOP_TEST_LOAD_IN_BAKE = ""
}
Write-Host ("REJOIN-TEST RESULT: " + $(if ($failed -eq 0) { "PASS" } else { "FAIL ($failed)" }))
exit $(if ($failed -eq 0) { 0 } else { 1 })
