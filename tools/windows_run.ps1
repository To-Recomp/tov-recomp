# Runs tov.exe once on Windows and keeps what it printed and wrote. Started on the console desktop (the game opens a window)
# by tools/windows_run.sh, which lays out the folder: bin\ (tov.exe, SDL3.dll), game\default.pe, game\data\, out\<run>\.
#   -Options 'A=1;B=2'   environment variables for the game
param([Parameter(Mandatory)][string]$Run, [int]$Seconds = 120, [string]$Options = '')
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
$out = Join-Path $PSScriptRoot "out\$Run"
New-Item -ItemType Directory -Force -Path $out | Out-Null
$env:TOV_CACHE = Join-Path $out 'save\cache'
$env:TOV_SCREENSHOT = Join-Path $out 'f%u.ppm'
foreach ($o in ($Options -split ';' | Where-Object { $_ -match '^\s*\w+=' })) { $k, $v = $o.Split('=', 2); [Environment]::SetEnvironmentVariable($k.Trim(), $v.Trim(), 'Process') }
@((Get-CimInstance Win32_OperatingSystem).Version, (Get-CimInstance Win32_Processor | Select-Object -First 1).Name,
  (Get-CimInstance Win32_VideoController | ForEach-Object { "$($_.Name) $($_.DriverVersion)" }),
  (Get-FileHash bin\tov.exe -Algorithm SHA256).Hash) | Set-Content "$out\machine.txt"
$p = Start-Process -FilePath (Join-Path $PSScriptRoot 'bin\tov.exe') -ArgumentList '--pe', 'game\default.pe', '--data', 'game\data' `
  -WorkingDirectory $PSScriptRoot -RedirectStandardOutput "$out\game.out.log" -RedirectStandardError "$out\game.log" -PassThru
$null = $p.Handle
# The game runs until the time is up; an earlier exit is a failure.
if ($p.WaitForExit($Seconds * 1000)) { "exited $($p.ExitCode) after $([int]($p.ExitTime - $p.StartTime).TotalSeconds) s" | Set-Content "$out\exit.txt" }
else { Stop-Process -Id $p.Id -Force; "running at $Seconds s: ended" | Set-Content "$out\exit.txt" }
