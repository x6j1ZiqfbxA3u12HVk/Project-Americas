# The one way to make the lifted compute pipelines before game runs (HANDOFF.md, "Standard procedures"):
#   powershell -NoProfile -File scripts\prebuild.ps1               (the compute programs game runs
#                                                                   dispatched, cache\d3d12\used.txt:
#                                                                   after a re-lift, so the run does not
#                                                                   compile them; user, 2026-12-08)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What lifted  (every installed lifted compute
#                                                                   program with each title root
#                                                                   signature lifted runs used,
#                                                                   cache\d3d12\title-roots; those runs
#                                                                   dispatched first)
# The game then loads them from the pipeline library instead of compiling them. Graphics and mesh
# pipelines are made by the runs (translated programs and their prebuild are gone, 2026-12-13).
# Heavy (driver compiles, GBs of memory): run it when nobody is testing, and never beside a game run
# (both write the pipeline library, cache\d3d12\host-pipelines.bin: the last to save keeps its own).
# It runs `americas --compile <what>` (runtime/compile.h) in a window of its own with the live
# progress view: done of how many, what was compiled or found in a cache, what is being compiled
# now, the time left. americas.exe supervises itself: when AMD's compiler crashes it or a worker
# passes the PC's memory, the items in flight are tried alone and the one that fails goes on cache\d3d12\prebuild-skip.txt; then it goes on.
# Pipelines are built in americas.exe because AMD's driver caches compiled code per executable.
# Logs: logs\compile.log (every item), logs\compile-supervisor.log.
# (-What lifted-used is the same as no -What.)
param([ValidateSet('lifted-used', 'lifted')][string]$What = 'lifted-used')
$arguments = @('--compile', $What)
$games = @(Get-CimInstance Win32_Process -Filter "Name='americas.exe'" | Where-Object { $_.CommandLine -notlike '*--compile*' })
if ($games.Count) { throw 'a game run is going: a prebuild beside it would lose pipelines (both save the library); end it first' }
# A classic console window (conhost), not a Windows Terminal tab (Windows 11 hands new consoles to
# Terminal): a Terminal tab took 12 % of the CPU drawing the live view (2026-12-02).
$exe = 'C:\Project Americas\build\release\bin\americas.exe'
Start-Process -FilePath conhost.exe -ArgumentList ("`"$exe`" " + ($arguments -join ' ')) -WorkingDirectory 'C:\Project Americas'
"started americas $($arguments -join ' ') in its own window (logs\compile.log)"
