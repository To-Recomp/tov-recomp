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
# Every 10 s: total CPU load, cores used by the game and by everything else, and the game's busiest threads (cores each).
# It tells a slow game from a busy machine, and one saturated thread from a saturated processor.
$cpuCount = [Environment]::ProcessorCount
$prevAll = @{}; $prevThreads = @{}; $clock = [Diagnostics.Stopwatch]::StartNew(); $last = 0.0
while ($clock.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Seconds 10
  if ($p.HasExited) { break }
  $now = $clock.Elapsed.TotalSeconds; $dt = $now - $last; $last = $now
  $all = @{}; Get-Process | ForEach-Object { $all[$_.Id] = $_.CPU }
  $game = 0.0; $others = 0.0
  foreach ($id in $all.Keys) { if ($prevAll.ContainsKey($id)) { $d = ($all[$id] - $prevAll[$id]) / $dt; if ($id -eq $p.Id) { $game = $d } else { $others += $d } } }
  $p.Refresh()
  $threads = @{}; foreach ($t in $p.Threads) { try { $threads[$t.Id] = $t.TotalProcessorTime.TotalSeconds } catch {} }
  $busiest = @($threads.Keys | Where-Object { $prevThreads.ContainsKey($_) } | ForEach-Object { ($threads[$_] - $prevThreads[$_]) / $dt } | Sort-Object -Descending | Select-Object -First 4 | ForEach-Object { '{0:N2}' -f $_ })
  ('t={0:N0}s load={1}% of {2} logical CPUs, game {3:N2} cores, others {4:N2}, game threads {5}' -f $now, (Get-CimInstance Win32_Processor).LoadPercentage, $cpuCount, $game, $others, ($busiest -join ' ')) | Add-Content "$out\load.txt"
  $prevAll = $all; $prevThreads = $threads
}
if ($p.HasExited) { "exited $($p.ExitCode) after $([int]($p.ExitTime - $p.StartTime).TotalSeconds) s" | Set-Content "$out\exit.txt" }
else { Stop-Process -Id $p.Id -Force; "running at $Seconds s: ended" | Set-Content "$out\exit.txt" }
