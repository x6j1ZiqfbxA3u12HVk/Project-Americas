# A shader change measured on one fixed workload (user, 2026-12-16: run fps moves with the scene
# and with what is still compiling, so it cannot judge an edit): the frame lab's frozen frame,
# replayed with the installed lifted programs (A) and with a variant's (B), the GPU time of each
# variant program and of the title's whole frame from AMERICAS_GPU_TIMING, the first replay of
# each side left out (it may wait for pipelines). The installed DXIL is put back and reloaded at the
# end, whatever happens.
#
#   1. a lab run:  powershell -NoProfile -File scripts\run-game.ps1 -Name lab-ab -Minutes 0 -StopAtStorage 0 -Start -Mute -Set AMERICAS_REPLAY=storage:165000,AMERICAS_GPU_TIMING=1
#   2. once "lab: frame ... captured":  powershell -NoProfile -File scripts\lab-ab.ps1 -Variant <dir> [-Replays 4]
#      <dir>: <marker>.dxil files (e.g. the .pc.dxil of an `am-shaders lift --raw <dir>` of the
#      programs, each copied to its 48-hex marker's name: the first 24 bytes of its .game.bin)
#   3. powershell -NoProfile -File scripts\lab.ps1 quit (the lab holds ~14 min before the title gives up)
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Variant,
  [int]$Replays = 4
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Project Americas'
$log = "$root\logs\run.log"
$lifted = "$root\cache\shaders\lifted"
$lab = Join-Path $PSScriptRoot 'lab.ps1'
$markers = @(Get-ChildItem -Path $Variant -Filter '*.dxil' | ForEach-Object { $_.BaseName } | Where-Object { $_ -match '^[0-9a-f]{48}$' })
if (-not $markers) { throw "no <marker>.dxil in $Variant" }
foreach ($m in $markers) { if (-not (Test-Path "$lifted\$m.dxil")) { throw "$m is not installed" } }
$backup = "$root\logs\lab\ab-backup"
New-Item -ItemType Directory -Force $backup | Out-Null
foreach ($m in $markers) { Copy-Item -Force "$lifted\$m.dxil" "$backup\$m.dxil" }
$prefixes = $markers | ForEach-Object { $_.Substring(0, 16) }

function Send-Lab([string[]]$commands) { & powershell -NoProfile -File $lab @commands | Out-Null }

function Use-Programs([string]$from) {
  foreach ($m in $markers) { Copy-Item -Force "$from\$m.dxil" "$lifted\$m.dxil" }
  Send-Lab (@($prefixes | ForEach-Object { "reload $_" }) + 'frame')
  Start-Sleep -Seconds 8  # the pipelines made again
  Send-Lab @('frame')
}

# $Replays replays; per replay past the first: the title's GPU ms and each variant program's.
function Measure-Frames {
  $start = (Get-Content $log).Count
  Send-Lab @("frame $Replays")
  $done = "lab: frame replayed ($Replays of $Replays)"
  do { Start-Sleep -Seconds 1; $lines = @(Get-Content $log | Select-Object -Skip $start) } while (-not ($lines | Where-Object { $_.StartsWith($done) }))
  Start-Sleep -Seconds 2
  $lines = @(Get-Content $log | Select-Object -Skip $start)
  $title = @(); $programs = @{}; $k = 0
  foreach ($l in $lines) {
    if ($l -match '^lab: frame replayed \((\d+) of') { $k = [int]$Matches[1]; continue }
    if ($k -lt 2) { continue }
    if ($l -match "the title's (\d+) ms") { $title += [double]$Matches[1]; continue }
    if ($l -match '^gpu timing: +([0-9.]+) ms in +\d+ calls .*lifted [A-Z]+ ([0-9a-f]{16})') {
      $p = $Matches[2]
      if ($prefixes -contains $p) { $programs[$p] += @([double]$Matches[1]) }
    }
  }
  [pscustomobject]@{ Title = $title; Programs = $programs }
}

function Get-Mean($v) { if (-not $v) { return $null }; ($v | Measure-Object -Average).Average }

try {
  Send-Lab @("set AMERICAS_GPU_TIMING=$($prefixes -join ',')")
  Send-Lab @('frame')
  $a = Measure-Frames
  Use-Programs $Variant
  $b = Measure-Frames
} finally {
  Use-Programs $backup
}
'{0,-18} {1,10} {2,10}' -f 'GPU ms a frame', 'installed', 'variant'
'{0,-18} {1,10:N1} {2,10:N1}' -f "the title's frame", (Get-Mean $a.Title), (Get-Mean $b.Title)
foreach ($p in $prefixes) {
  '{0,-18} {1,10:N2} {2,10:N2}' -f $p, (Get-Mean $a.Programs[$p]), (Get-Mean $b.Programs[$p])
}
"(replays 2-$Replays of each side; a program without a value ran under the report's cut or not in this frame)"
