# The one way to compile every shader and pipeline before game runs (HANDOFF.md, "Standard procedures"):
#   powershell -NoProfile -File scripts\prebuild.ps1               (what the game's pipelines need)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What all     (then every other program too)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What used    (only what the last game run used,
#                                                                    cache\d3d12\used.txt, in its order)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What used -TodaysForm
#                                                                  (the same, every program used in
#                                                                   today's translation: "<marker> all"
#                                                                   on current-form.txt; the older forms
#                                                                   the refresh keeps are left for the
#                                                                   programs not used)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What lifted  (lifted mode: every installed
#                                                                   lifted compute program with each
#                                                                   title root signature lifted runs
#                                                                   used, cache\d3d12\title-roots;
#                                                                   those runs dispatched first. The
#                                                                   game then loads them, not compiles)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What lifted-used
#                                                                  (the same, only the compute programs
#                                                                   game runs dispatched, used.txt: after
#                                                                   a re-lift, so the run does not compile
#                                                                   them; user, 2026-12-08)
# Heavy (driver compiles, GBs of memory): run it when nobody is testing, and never beside a game run
# (both write the pipeline library, cache\d3d12\host-pipelines.bin: the last to save keeps its own).
# It runs `americas --compile [all]` (runtime/compile.h) in a window of its own with the live
# progress view: steps (shaders, compute, graphics and mesh pipelines), done of how many, what was
# compiled or found in a cache, what is being compiled now, the time left. americas.exe supervises
# itself: when AMD's compiler crashes it or a worker passes the PC's memory, the items in flight are
# tried alone and the one that fails goes on cache\d3d12\prebuild-skip.txt; then it goes on.
# Pipelines are built in americas.exe because AMD's driver caches compiled code per executable.
# Logs: logs\compile.log (every item), logs\compile-supervisor.log.
# (-What wanted and -What graphics, the old names, do the same as no -What.)
param([string]$What = 'wanted', [switch]$TodaysForm)
$arguments = @('--compile')
if ($What -eq 'all') { $arguments += 'all' }
if ($What -eq 'used') { $arguments += 'used' }
if ($What -eq 'lifted') { $arguments += 'lifted' }
if ($What -eq 'lifted-used') { $arguments += 'lifted-used' }
$games = @(Get-CimInstance Win32_Process -Filter "Name='americas.exe'" | Where-Object { $_.CommandLine -notlike '*--compile*' })
if ($games.Count) { throw 'a game run is going: a prebuild beside it would lose pipelines (both save the library); end it first' }
if ($TodaysForm) {
  if ($What -ne 'used') { throw '-TodaysForm goes with -What used (no mass recompile)' }
  $env:AMERICAS_TODAYS_FORM = '1'  # inherited by the window (runtime/compile.cpp)
}
# A classic console window (conhost), not a Windows Terminal tab (Windows 11 hands new consoles to
# Terminal): a Terminal tab took 12 % of the CPU drawing the live view (2026-12-02).
$exe = 'C:\Project Americas\build\release\bin\americas.exe'
Start-Process -FilePath conhost.exe -ArgumentList ("`"$exe`" " + ($arguments -join ' ')) -WorkingDirectory 'C:\Project Americas'
"started americas $($arguments -join ' ')$(if ($TodaysForm) { ' (today''s form for every program used)' }) in its own window (logs\compile.log)"
