# The one way to start a test run of the game (HANDOFF.md, "Standard procedures").
# Opens a console window of its own (the user watches it), runs the world script to the world (or,
# with -Menus, no script; with -Start, A pressed until the world loads and nothing after), DRED only with -Dred, the memory cap, and any AMERICAS_* switches. When the run ends
# (its timeout, the window closed, or the game stopped with `Stop-Process -Name americas`) its log is
# kept as logs\run-<MMdd-HHmm>-<Name>.txt. Refuses to start while a game runs.
#
#   powershell -NoProfile -File scripts\run-game.ps1 -Name stats -Minutes 20 -Set AMERICAS_PIPELINE_STATS=1,AMERICAS_DUMP_TARGETS=1
param(
  [Parameter(Mandatory = $true)][string]$Name,  # what the run tests, a few words: names its log
  [int]$Minutes = 15,                           # it ends itself after this (thread stacks in logs\hang.txt); 0: no time limit
  [int]$MemoryMiB = 0,                          # a commit cap (--memory-limit), e.g. to stand for a smaller PC; 0: none,
                                                # the runtime reads what Windows has left to commit at each commit
  [string[]]$Set = @(),                         # AMERICAS_* switches, NAME=value (comma-separated works too; a value may hold commas)
  [switch]$Menus,                               # no menu script: the game waits in its menus
  [switch]$Start,                               # A (Enter) pressed until the intro video draws, then every 3 s until the
                                                # world loads (35,000 storage requests: dialogs such as "error loading" take
                                                # another press), then nothing (user, 2026-12-03)
  [switch]$Dred,                                # DRED on (diagnosis: a lost device names its work; off by default as in a
                                                # shipped game: it names every draw, dispatch and ExecuteIndirect, user 2026-12-17)
  [switch]$Mute,                                # the game's sound muted (AMERICAS_MUTE=1; test runs, user 2026-12-14)
  [string]$Bench = '',                          # the benchmark: a camera flight along this route file (AMERICAS_BENCH,
                                                # src\runtime\bench.h); muted, and the run ends at its `bench: done`
  [string]$StopWhen = '',                       # end the run once its log has this many lines matching (regex) ...
  [int]$StopCount = 1,                          # ... (scripts\stop-run-when.ps1)
  [int]$StopAtStorage = 130000,                 # or once this many storage requests were made (the world is in by then; 0: off)
  [int[]]$CaptureAtStorage = @(),               # pictures (logs\script-N.bmp) at these storage counts, not every 30 s:
                                                # the menu script up to its first capture, then `storage N` + `capture` each
  [switch]$MemoryTrace,                         # a Radeon Memory Visualizer trace of the run, dumped when -StopWhen or
                                                # -StopAtStorage ends it, or at the first commit refused for the memory
                                                # limit: logs\rmv\run-<stamp>-<Name>.rmv, read by am-rmv into .txt
                                                # beside it (where the video memory is, the driver's included)
  [switch]$GpuProfile                           # with -Bench: a Radeon GPU Profiler capture of one frame at the first
                                                # loaded area's midpoint: logs\rgp\run-<stamp>-<Name>.rgp (open it in
                                                # RadeonGPUProfiler.exe in tools\rdts\...)
)
$ErrorActionPreference = 'Stop'
if ($Bench) {
  $Bench = (Resolve-Path $Bench).Path
  $Mute = $true
  if (-not $StopWhen) { $StopWhen = '^bench: done'; $StopCount = 1 }
  $StopAtStorage = 0
}
# One game run at a time, and none beside a compile (americas --compile, scripts\prebuild.ps1):
# both save the pipeline library (cache\d3d12\host-pipelines.bin), and the last to save drops what
# the other added since it opened it.
$games = @(Get-CimInstance Win32_Process -Filter "Name='americas.exe'" | Where-Object { $_.CommandLine -notlike '*--compile*' })
if ($games.Count) {
  throw 'a game run is still going: end it first (Stop-Process -Name americas); one run at a time'
}
$compiles = @(Get-CimInstance Win32_Process -Filter "Name='americas.exe'" | Where-Object { $_.CommandLine -like '*--compile*' })
if ($compiles.Count) {
  throw 'a compile (scripts\prebuild.ps1) is going: let it finish first (a run beside it would lose pipelines from the library)'
}
$root = 'C:\Project Americas'
if ($GpuProfile -and -not $Bench) { throw '-GpuProfile needs -Bench: the flight asks for the capture in a loaded area' }
if ($GpuProfile -and $MemoryTrace) { throw '-GpuProfile and -MemoryTrace each need the CLI: one at a time' }
if ($MemoryTrace -and $Minutes -le 0) { throw '-MemoryTrace needs a time limit (-Minutes): its recorder records that long' }
if ($MemoryTrace -and -not ($StopWhen -or $StopAtStorage -gt 0)) {
  throw '-MemoryTrace needs -StopWhen or -StopAtStorage: the trace is dumped when they end the run, while the game still runs'
}
# No commit cap of our own by default (HANDOFF rule 4: no invented caps): the runtime reads what
# Windows has left to commit at each of the title's commits (TitleMemory::commit_room_for). A cap
# taken here at start went stale as other programs committed and let go: run 1215-1335 was refused
# at its start's 20.0 GiB with 23.7 GiB free soon after. (Before 2026-12-03: a fixed 32 GiB.)
$stamp = Get-Date -Format 'MMdd-HHmm'
$safe = ($Name -replace '[^A-Za-z0-9_-]', '-')
$keep = "$root\logs\run-$stamp-$safe.txt"
# The map of the build that runs, beside the kept log (analyze-run.py names addresses with it even
# after later builds).
Copy-Item -Force "$root\build\release\bin\americas_rt.map" "$keep.map" -ErrorAction SilentlyContinue
$lines = @('@echo off', "title Project Americas: $safe", "cd /d `"$root`"")
if ($Start) {
  # 03fe8796 is the intro video's pixel program: the press that starts the game has been taken.
  # The menus stop near 20,000-30,000 requests while they wait for a press; the world's load
  # takes them past 100,000 (run 1203-0635).
  $steps = @('A until draw 03fe8796', 'A until storage 35000')
  foreach ($n in ($CaptureAtStorage | Sort-Object)) { $steps += "storage $n"; $steps += 'capture' }
  $lines += "set AMERICAS_SCRIPT=$($steps -join ';')"
} elseif (-not $Menus) {
  $script = "$root\scripts-run\to-world.txt"
  if ($CaptureAtStorage.Count) {
    # The menus as to-world.txt goes through them, then a picture at each storage count (judge them
    # with scripts\picture-stats.py: numbers, not the pictures themselves).
    $menu = @()
    foreach ($l in (Get-Content $script)) { if ($l -match '^\s*capture') { break }; $menu += $l }
    foreach ($n in ($CaptureAtStorage | Sort-Object)) { $menu += "storage $n"; $menu += 'capture' }
    New-Item -ItemType Directory -Force "$root\tools\runs" | Out-Null
    $script = "$root\tools\runs\script-$stamp-$safe.txt"
    Set-Content -Path $script -Value $menu -Encoding ASCII
  }
  $lines += "set AMERICAS_SCRIPT=@$script"
}
# The memory trace (-MemoryTrace): the runtime has it dumped at its first commit refused for the
# memory limit, the run's height (the title fails lines later, and a trace not dumped while the game
# runs is lost).
$trace = "$root\logs\rmv\run-$stamp-$safe.rmv"
if ($MemoryTrace) { $lines += "set AMERICAS_RMV_TRACE=$trace" }
# The GPU profile (-GpuProfile): the bench asks for it (<profile>.dump) at its first loaded area's midpoint.
$rgp = "$root\logs\rgp\run-$stamp-$safe.rgp"
if ($GpuProfile) { $lines += "set AMERICAS_RGP_PROFILE=$rgp" }
if ($Dred) { $lines += 'set AMERICAS_D3D12_DRED=1' }
if ($Mute) { $lines += 'set AMERICAS_MUTE=1' }
if ($Bench) { $lines += "set AMERICAS_BENCH=$Bench" }
foreach ($item in $Set) {
  foreach ($s in ($item -split ',(?=\s*AMERICAS_)')) {  # a value's own commas stay (AMERICAS_SKIP_DRAWS=a,b)
    $s = $s.Trim()
    if (-not $s) { continue }
    if ($s -notmatch '^AMERICAS_[A-Z0-9_]+=') { throw "not an AMERICAS_* switch: $s" }
    $lines += "set $s"
  }
}
$lines += "`"$root\build\release\bin\americas.exe`"$(if ($Minutes -gt 0) { " --timeout $($Minutes * 60)" })$(if ($MemoryMiB -gt 0) { " --memory-limit $MemoryMiB" })"
$lines += 'set CODE=%ERRORLEVEL%'
$lines += "copy /y `"$root\logs\run.log`" `"$keep`" >nul"
$lines += 'echo.'
$lines += "echo Run ended (code %CODE%); its log is kept as $keep. This window closes in 10 s."
$lines += 'timeout /t 10 /nobreak >nul'
New-Item -ItemType Directory -Force "$root\tools\runs" | Out-Null
$cmd = "$root\tools\runs\run-$stamp-$safe.cmd"
Set-Content -Path $cmd -Value $lines -Encoding ASCII
# The memory trace's recorder (am-rmv --record: AMD's RadeonDeveloperPanelCLI under a pseudo console)
# traces the game only if the game creates its device after the CLI enabled tracing: it says so
# with <trace>.ready, and the game starts after that.
# The GPU profile's recorder is the same, in profiling mode.
if ($MemoryTrace -or $GpuProfile) {
  $cli = "$root\tools\rdts\RadeonDeveloperToolSuite-2026-10-02-1872\RadeonDeveloperPanelCLI.exe"
  $recorded = if ($GpuProfile) { $rgp } else { $trace }
  $recorder = Start-Process -PassThru -WindowStyle Hidden -FilePath "$root\build\release\bin\am-rmv.exe" -ArgumentList @(
    '--record', "`"$recorded`"", '--cli', "`"$cli`"", '--process', 'americas', '--minutes', ($Minutes + 5),
    '--mode', $(if ($GpuProfile) { 'profiling' } else { 'memory' }))
  while (-not (Test-Path "$recorded.ready")) {
    if ($recorder.HasExited) { throw "the recorder ended before the game started (see $([System.IO.Path]::ChangeExtension($recorded, '.cli.txt')))" }
    Start-Sleep -Milliseconds 100
  }
}
# `cmd /c` inside `start`: the window closes when the run ends (a bare `start x.cmd` keeps it open
# at a prompt). Windows left over from earlier runs (at a prompt, the game gone) are closed first.
Get-CimInstance Win32_Process -Filter "Name='cmd.exe'" |
  Where-Object { $_.CommandLine -like "*$root\tools\runs\*" } |
  ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
# A classic console window (conhost), not a Windows Terminal tab: two runs' tabs stopped reading the
# game's output and hung (the game's logging no longer waits for the console, but the tab was dead).
Start-Process -FilePath conhost.exe -ArgumentList "cmd.exe /c `"$cmd`"" -WorkingDirectory $root
# The shader dashboard open beside every run (user, 2026-12-10): opened here unless it is already
# (a python running scripts\shaders-dashboard.py without --once, its one-picture form).
$boards = @(Get-CimInstance Win32_Process -Filter "Name='python.exe'" |
  Where-Object { $_.CommandLine -like '*shaders-dashboard.py*' -and $_.CommandLine -notlike '*--once*' })
if (-not $boards.Count) {
  # In a conhost window, as the run's: started as a bare powershell.exe from a run started by an
  # agent's shell, it was gone at once (run 106).
  Start-Process -FilePath conhost.exe -ArgumentList "powershell.exe -NoExit -ExecutionPolicy Bypass -File `"$PSScriptRoot\shaders-dashboard.ps1`"" -WorkingDirectory (Split-Path $PSScriptRoot)
  'shader dashboard opened'
} else {
  "shader dashboard already open (pid $($boards[0].ProcessId))"
}
# Runs end as soon as they have answered (HANDOFF rule 6): at -StopWhen's lines, or at
# -StopAtStorage storage requests (the user, 2026-12-02: ~130,000 is well into the world).
if ($StopWhen -or $StopAtStorage -gt 0) {
  $watch = @('-NoProfile', '-WindowStyle', 'Hidden', '-File', "`"$PSScriptRoot\stop-run-when.ps1`"", '-Count', $StopCount, '-Storage', $StopAtStorage)
  if ($StopWhen) { $watch += @('-Pattern', "`"$StopWhen`"") }
  if ($MemoryTrace) { $watch += @('-MemoryTrace', "`"$trace`"") }
  Start-Process -FilePath powershell.exe -ArgumentList $watch -WindowStyle Hidden
}
"started $stamp '$safe' ($(if ($Minutes -gt 0) { "$Minutes min" } else { 'no time limit' }), $MemoryMiB MiB, switches: $($Set -join ',')); ends at: $(if ($StopWhen) { "$StopCount x '$StopWhen' or " })$(if ($StopAtStorage) { "$StopAtStorage storage requests or " })$(if ($Minutes -gt 0) { "$Minutes min" } else { 'its window closed' }); log kept as $keep when it ends$(if ($MemoryTrace) { "; memory trace $trace" })$(if ($GpuProfile) { "; GPU profile $rgp" })"
