# The shader service (am-shaders serve), the one way to start and stop it (HANDOFF.md, "Standard
# procedures"). A game run starts it by itself in demand mode (only what the game asks for); start it
# by hand (everything mode: the backlog) only when no run is being measured, and stop it before one.
#
#   powershell -NoProfile -File scripts\shader-service.ps1           start it (window of its own)
#   powershell -NoProfile -File scripts\shader-service.ps1 -Stop     stop every running service
#   powershell -NoProfile -File scripts\shader-service.ps1 -Status   is one running; its last lines
param([switch]$Stop, [switch]$Status, [switch]$Serve)
$root = 'C:\Project Americas'
$dir = "$root\cache\shaders\service"
if ($Status) {
  $p = Get-Process | Where-Object { $_.ProcessName -like 'am-shaders*' }
  if ($p) { $p | Select-Object Id, ProcessName | Format-Table -AutoSize } else { 'no shader service running' }
  if (Test-Path "$root\logs\serve.txt") { Get-Content "$root\logs\serve.txt" -Tail 3 }
  return
}
if ($Stop) {
  Get-Process | Where-Object { $_.ProcessName -like 'am-shaders*' } | Stop-Process -Force
  'shader service stopped (programs it was compiling are compiled again next time)'
  return
}
if ($Serve) {
  # Inside the service's own window: its output also goes to logs\serve.txt (UTF-8).
  $Host.UI.RawUI.WindowTitle = 'Project Americas shader service'
  Set-Location $root
  $exe = Get-Content "$dir\launch.txt" -TotalCount 1
  & $exe serve 7 2>&1 | ForEach-Object {
    $_
    [System.IO.File]::AppendAllText("$root\logs\serve.txt", "$_`r`n")
  }
  return
}
# Start: a copy named by the build's size and time (a game run then sees it as current), in a window
# of its own through WMI (a process started from a tool call otherwise ends with the call).
$built = "$root\build\release\bin\am-shaders.exe"
$f = Get-Item $built
$id = '{0:x}-{1:x}' -f $f.Length, $f.LastWriteTimeUtc.ToFileTimeUtc()
$copy = Join-Path $dir "am-shaders-$id.exe"
if (-not (Test-Path $copy)) { Copy-Item $built $copy }
(Get-Item $copy).LastWriteTimeUtc = $f.LastWriteTimeUtc
Set-Content -Path (Join-Path $dir 'launch.txt') -Value $copy -Encoding ASCII
$startup = New-CimInstance -ClassName Win32_ProcessStartup -ClientOnly -Property @{ ShowWindow = [uint16]1 }
$self = $MyInvocation.MyCommand.Path
$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{
  CommandLine = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$self`" -Serve"
  CurrentDirectory = $root
  ProcessStartupInformation = $startup
}
"shader service: $copy (launcher pid $($r.ProcessId), result $($r.ReturnValue))"
