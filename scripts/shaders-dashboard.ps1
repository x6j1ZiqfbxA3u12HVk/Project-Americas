# The shader dashboard (scripts\shaders-dashboard.py) in its own console:
#
#   start powershell -ArgumentList '-NoExit','-ExecutionPolicy','Bypass','-File','scripts\shaders-dashboard.ps1'
#
# The script's path is quoted here ("Project Americas" has a space).
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest)
$host.UI.RawUI.WindowTitle = 'Project Americas: GPU programs'
& python -I (Join-Path $PSScriptRoot 'shaders-dashboard.py') @Rest
