# A console that follows the decompile's work as it happens: every program lifted (am-shaders lift
# writes a line a program on stderr), every round trip (scripts\roundtrip.py, a line a program on
# stderr), and the summaries. Long jobs write their output to C:\Project Americas\logs\work.log;
# this follows that file (or the files given), from their current end, in colour.
#
#   start powershell -NoExit -File scripts\progress.ps1 [-FromStart] [<log file> ...]
#
# identical / lifted: green; different: yellow; refused, failed, LOST, errors: red; ===== a step: cyan.
param([switch]$FromStart, [Parameter(ValueFromRemainingArguments = $true)][string[]]$Files)
if (-not $Files) { $Files = @('C:\Project Americas\logs\work.log') }

$host.UI.RawUI.WindowTitle = 'Project Americas: progress'
$at = @{}
foreach ($f in $Files) {
    $at[$f] = if (-not $FromStart -and (Test-Path $f)) { (Get-Item $f).Length } else { 0 }
    Write-Host "following $f" -ForegroundColor DarkGray
}

function Show-Line([string]$line) {
    $colour = 'Gray'
    if ($line -match '^=====|^round trip \d\d:\d\d|^time:|programs:|^now \d+ identical') { $colour = 'Cyan' }
    elseif ($line -match 'LOST|Traceback|[Ee]rror|failed|refused|unfinished|unassembled|unreadable|rows differ') { $colour = 'Red' }
    elseif ($line -match '\bdifferent\b|pc invalid|root signature') { $colour = 'Yellow' }
    elseif ($line -match '\bidentical\b|\blifted\b') { $colour = 'Green' }
    Write-Host $line -ForegroundColor $colour
}

while ($true) {
    foreach ($f in $Files) {
        if (-not (Test-Path $f)) { continue }
        $len = (Get-Item $f).Length
        if ($len -lt $at[$f]) { $at[$f] = 0 }  # the file was started again
        if ($len -eq $at[$f]) { continue }
        $s = [IO.File]::Open($f, 'Open', 'Read', 'ReadWrite,Delete')
        try {
            $null = $s.Seek($at[$f], 'Begin')
            $buf = New-Object byte[] ($len - $at[$f])
            $n = $s.Read($buf, 0, $buf.Length)
        } finally { $s.Close() }
        # Only whole lines; a half-written one waits for the next look.
        $text = [Text.Encoding]::UTF8.GetString($buf, 0, $n)
        $end = $text.LastIndexOf("`n")
        if ($end -lt 0) { continue }
        $at[$f] += [Text.Encoding]::UTF8.GetByteCount($text.Substring(0, $end + 1))
        foreach ($line in $text.Substring(0, $end).Split("`n")) { Show-Line $line.TrimEnd("`r") }
    }
    Start-Sleep -Milliseconds 300
}
