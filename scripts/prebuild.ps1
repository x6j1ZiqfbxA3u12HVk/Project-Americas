# The one way to prebuild pipelines into the driver cache (HANDOFF.md, "Standard procedures"):
#   powershell -NoProfile -File scripts\prebuild.ps1 -What wanted     (compute programs runs dispatched, then graphics)
#   powershell -NoProfile -File scripts\prebuild.ps1 -What graphics   (graphics and mesh pipelines only)
# Heavy (driver compiles, GBs of memory): run it when nobody is testing. Formerly tools\step3\prebuild-americas.ps1.
# Builds pipelines in americas.exe itself (americas --prebuild: AMD's driver caches compiled code
# per executable, so only builds in americas.exe serve game runs). Samples its private bytes every
# 0.5 s; past -StopGB it ends the build, puts the program it was on in cache\d3d12\prebuild-skip.txt
# and starts again (what was built is found at once).
# Graphics (-What graphics): when AMD's compiler crashes the process, the pipelines that were being
# built are tried again one at a time (AMERICAS_PREBUILD_ONLY, AMERICAS_PREBUILD_JOBS=1); the one it
# crashes on alone goes on the skip list, and the build goes on with every thread.
# Log: logs\prebuild.log (americas'), summary in cache\shaders\bench\prebuild-americas.txt.
param([string]$What = 'wanted', [double]$StopGB = 16, [int]$Tries = 40)
$sum = 'C:\Project Americas\cache\shaders\bench\prebuild-americas.txt'
$plog = 'C:\Project Americas\logs\prebuild.log'
$skip = 'C:\Project Americas\cache\d3d12\prebuild-skip.txt'
$suspects = 'C:\Project Americas\cache\d3d12\prebuild-suspects.txt'
"start $(Get-Date -Format s): $What, cap $StopGB GB" | Out-File $sum -Append -Encoding utf8
Remove-Item Env:AMERICAS_PREBUILD_ONLY, Env:AMERICAS_PREBUILD_JOBS -ErrorAction SilentlyContinue
$alone = $false  # building the suspects one at a time
for ($t = 0; $t -lt $Tries; $t++) {
  $p = Start-Process -FilePath 'C:\Project Americas\build\release\bin\americas.exe' -ArgumentList '--prebuild', $What -WorkingDirectory 'C:\Project Americas' -PassThru -WindowStyle Minimized
  $peak = 0; $killed = $false
  while (-not $p.HasExited) {
    try { $p.Refresh(); $b = $p.PrivateMemorySize64; if ($b -gt $peak) { $peak = $b } } catch {}
    if ($b -gt $StopGB * 1GB) { $p.Kill(); $killed = $true; break }
    Start-Sleep -Milliseconds 500
  }
  $p.WaitForExit()
  $last = (Select-String -Path $plog -Pattern 'prebuild: building (\S+)' | Select-Object -Last 1)
  if ($killed -and $last) {
    $m = $last.Matches[0].Groups[1].Value
    $m | Out-File $skip -Append -Encoding ascii
    "{0:HH:mm:ss} past {1} GB on {2}: skipped from now on" -f (Get-Date), $StopGB, $m | Out-File $sum -Append -Encoding utf8
    continue
  }
  $finished = Select-String -Path $plog -Pattern 'prebuild: (graphics )?done' -Quiet
  if ($What -eq 'graphics' -and -not $finished) {
    # Crashed: the pipelines begun and not ended were in flight.
    $begun = @(Select-String -Path $plog -Pattern 'prebuild: building (.+)$' | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
    $ended = @(Select-String -Path $plog -Pattern 'prebuild: (.+): (built \(or found\)|FAILED) in' | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
    # Recipes can share a name (the same programs with other states): a name is in flight when it
    # was begun more often than it ended.
    $count = @{}
    foreach ($n in $begun) { $count[$n] = 1 + [int]$count[$n] }
    foreach ($n in $ended) { $count[$n] = [int]$count[$n] - 1 }
    $inflight = @($count.Keys | Where-Object { $count[$_] -gt 0 })
    if ($alone -and $inflight.Count -ge 1) {
      $bad = $inflight[0]
      $bad | Out-File $skip -Append -Encoding ascii
      @(Get-Content $suspects | Where-Object { $_.Trim() -ne $bad -and -not ($count.ContainsKey($_.Trim()) -and $count[$_.Trim()] -le 0) }) | Out-File $suspects -Encoding ascii
      "{0:HH:mm:ss} the compiler crashed on {1} alone: skipped from now on" -f (Get-Date), $bad | Out-File $sum -Append -Encoding utf8
      if ((Get-Content $suspects | Where-Object { $_.Trim() }).Count -eq 0) {
        $alone = $false
        Remove-Item Env:AMERICAS_PREBUILD_ONLY, Env:AMERICAS_PREBUILD_JOBS -ErrorAction SilentlyContinue
      }
      continue
    }
    if ($inflight.Count -ge 1) {
      $inflight | Out-File $suspects -Encoding ascii
      "{0:HH:mm:ss} the compiler crashed (exit {1}) with {2} in flight: each again alone" -f (Get-Date), $p.ExitCode, $inflight.Count | Out-File $sum -Append -Encoding utf8
      $alone = $true
      $env:AMERICAS_PREBUILD_ONLY = $suspects
      $env:AMERICAS_PREBUILD_JOBS = '1'
      continue
    }
  }
  if ($alone) {
    # The suspects built one at a time without a crash: back to everything, every thread.
    "{0:HH:mm:ss} the suspects built alone without a crash: on with every thread" -f (Get-Date) | Out-File $sum -Append -Encoding utf8
    $alone = $false
    Remove-Item Env:AMERICAS_PREBUILD_ONLY, Env:AMERICAS_PREBUILD_JOBS -ErrorAction SilentlyContinue
    continue
  }
  $done = (Select-String -Path $plog -Pattern 'prebuild: (graphics )?done' | Select-Object -Last 1).Line
  "{0:HH:mm:ss} {1} (exit {2}, peak {3:N1} GB)" -f (Get-Date), $done, $p.ExitCode, ($peak / 1GB) | Out-File $sum -Append -Encoding utf8
  break
}
Get-Content $sum
