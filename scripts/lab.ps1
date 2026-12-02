# Sends commands to the frame lab (a game run with AMERICAS_REPLAY, frozen at its captured frame:
# src\runtime\d3d12x\replay.cpp) and prints its answers ("lab:" lines of logs\run.log) once each
# command has answered or -Seconds have passed.
#
#   powershell -NoProfile -File scripts\lab.ps1 frame
#   powershell -NoProfile -File scripts\lab.ps1 "watch 03ff2773239608fd" frame
#   powershell -NoProfile -File scripts\lab.ps1 dump "shot before" "reload ecfa80d5" frame "shot after"
#   powershell -NoProfile -File scripts\lab.ps1 quit
[CmdletBinding(PositionalBinding = $false)]
param(
  [Parameter(Mandatory = $true, ValueFromRemainingArguments = $true)][string[]]$Commands,
  [int]$Seconds = 300  # by name only
)
$ErrorActionPreference = 'Stop'
$root = 'C:\Project Americas'
$log = "$root\logs\run.log"
if (-not (Get-Process -Name americas -ErrorAction SilentlyContinue)) { throw 'no game runs (start one with run-game.ps1 -Set AMERICAS_REPLAY=world+10)' }
$before = @(Select-String -Path $log -Pattern '^lab: ' -ErrorAction SilentlyContinue).Count
if ($before -lt 2) { throw 'the lab has not captured its frame yet (no "lab: frame ... captured" line)' }
# Written whole, then renamed: the lab takes the file once its size holds still.
New-Item -ItemType Directory -Force "$root\logs\lab" | Out-Null
$tmp = "$root\logs\lab\do.tmp"
Set-Content -Path $tmp -Value $Commands -Encoding ASCII
Move-Item -Force $tmp "$root\logs\lab\do.txt"
$deadline = (Get-Date).AddSeconds($Seconds)
do {
  Start-Sleep -Milliseconds 500
  $lines = @(Select-String -Path $log -Pattern '^lab: ' -ErrorAction SilentlyContinue)
  $alive = [bool](Get-Process -Name americas -ErrorAction SilentlyContinue)
} while ($alive -and $lines.Count - $before -lt $Commands.Count -and (Get-Date) -lt $deadline)
$lines | Select-Object -Skip $before | ForEach-Object { $_.Line }
if (-not $alive) { 'the game has ended' }
