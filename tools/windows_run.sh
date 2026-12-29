#!/bin/bash
# Run a prepared Windows build (the bin/ folder tov-prepare writes) on a Windows machine reached over SSH (PowerShell shell, administrator,
# rsync from MSYS2), on its console desktop, and bring the log and screenshots back.
#
#   tools/windows_run.sh <pack dir> <default.pe> <disc data dir> <out dir> [seconds, default 120] ['A=1;B=2']
#
# Environment: WIN_HOST (SSH alias, default win), WIN_DEST (folder under the remote home, default tov-win), TOP_RECOMP_DIR
# (holds tools/win_console.ps1, default ../top-recomp). The game and the build stay on the owner's machines.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
PACK=${1:?usage: windows_run.sh <pack> <default.pe> <data> <out> [seconds] [options]}
PE=${2:?}; DATA=${3:?}; OUT=${4:?}; SECS=${5:-120}; OPTIONS=${6:-}
HOST=${WIN_HOST:-win}; DEST=${WIN_DEST:-tov-win}
TOP=${TOP_RECOMP_DIR:-$HERE/../top-recomp}
# The SSH connection to a Windows machine drops now and then (rsync exit 12): try three times.
retry() { local n; for n in 1 2 3; do "$@" && return 0; echo "[windows] '$1' failed (try $n of 3)" >&2; sleep 5; done; return 1; }
ssh "$HOST" "New-Item -ItemType Directory -Force '$DEST/bin','$DEST/game/data','$DEST/out' | Out-Null"
retry nice -n 19 rsync -az "$PACK/" "$HOST:$DEST/bin/"
retry nice -n 19 rsync -a --partial "$PE" "$HOST:$DEST/game/default.pe"
retry nice -n 19 rsync -a --partial "$DATA/" "$HOST:$DEST/game/data/"
retry nice -n 19 rsync -az "$HERE/tools/windows_run.ps1" "$TOP/tools/win_console.ps1" "$HOST:$DEST/"
# The machine is shared with other game builds and runs: a measurement next to one is worthless. Wait (at most
# WIN_QUIET_MAX seconds, default 3600) until no other game runs and the total CPU use is under 25 %; nothing is stopped.
busy() { ssh "$HOST" "@(Get-Process | Where-Object { \$_.ProcessName -match 'recomp|_boot|-game|^tov$|^tos|dolphin' }).Count -gt 0 -or (Get-CimInstance Win32_Processor).LoadPercentage -ge 25" | tr -d '\r\n'; }
waited=0
while [ "$(busy)" = True ] && [ "$waited" -lt "${WIN_QUIET_MAX:-3600}" ]; do sleep 30; waited=$((waited + 30)); done
[ "$waited" -eq 0 ] || echo "[windows] waited $waited s for a quiet machine" >&2
RUN=run-$(date +%H%M%S)
ssh "$HOST" "Set-Location '$DEST'; & ./win_console.ps1 -Script ./windows_run.ps1 -ScriptArgs '-Run','$RUN','-Seconds','$SECS','-Options','$OPTIONS' -TimeoutS $((SECS + 180))"
mkdir -p "$OUT"
retry nice -n 19 rsync -az --exclude save "$HOST:$DEST/out/$RUN/" "$OUT/"
cat "$OUT/exit.txt"
