# Ends the running game once its log has answered (HANDOFF rule 6: stop a run as soon as it has
# answered). Started hidden by scripts\run-game.ps1 for -StopWhen; not run by hand. Every 2 s it
# counts the lines of logs\run.log that match the pattern; at -Count of them (or once the
# "dstorage: N requests so far" count reaches -Storage) it stops americas.exe, whose log
# run-game.ps1's window then keeps. It also ends when the game does. With -MemoryTrace (run-game.ps1
# -MemoryTrace), it first has the recorder (am-rmv --record) dump the trace and waits for it: the
# trace is saved only while the game is still running.
param(
  [string]$Pattern = '',  # a regular expression over the log's lines
  [int]$Count = 1,        # how many matching lines end the run
  [int]$Storage = 0,      # or: end once this many storage requests were made (0: not used)
  [string]$MemoryTrace = ''  # the run's trace file (am-rmv --record records it)
)
$log = 'C:\Project Americas\logs\run.log'
Start-Sleep -Seconds 20  # the game has started its new log by now
while ($true) {
  Start-Sleep -Seconds 2
  if (-not (Get-Process -Name americas -ErrorAction SilentlyContinue)) { exit 0 }
  if (-not (Test-Path $log)) { continue }
  $done = $false
  if ($Pattern) {
    $n = @(Select-String -Path $log -Pattern $Pattern -ErrorAction SilentlyContinue).Count
    if ($n -ge $Count) { $done = $true }
  }
  if (-not $done -and $Storage -gt 0) {
    $last = Select-String -Path $log -Pattern 'dstorage: (\d+) requests so far' -ErrorAction SilentlyContinue | Select-Object -Last 1
    if ($last -and [int64]$last.Matches[0].Groups[1].Value -ge $Storage) { $done = $true }
  }
  if ($done) {
    if ($MemoryTrace) {
      # The recorder takes the request away once the trace is saved (or the dump failed).
      $request = "$MemoryTrace.dump"
      Set-Content -Path $request -Value 'dump' -Encoding ASCII
      while ((Test-Path $request) -and (Get-Process -Name americas -ErrorAction SilentlyContinue) -and
             (Get-Process -Name am-rmv -ErrorAction SilentlyContinue)) {
        Start-Sleep -Seconds 1
      }
    }
    Stop-Process -Name americas -ErrorAction SilentlyContinue
    exit 0
  }
}
