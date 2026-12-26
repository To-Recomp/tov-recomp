#!/bin/bash
# Play a running x360-jp build from a New Game to the first battle (the intro of the fight against the knights Adecor and
# Boccos in the Royal Quarter mansion). The state is reached by script, not by a player: say so in reports. The route is
# documented in docs/runtime.md; every step is a play_live.py command, so it can be re-run in pieces.
#
#   tools/route_first_battle.sh   start the game, boot, New Game, walk, stop at the battle balloons
#
# Environment: TOV (binary, default /var/tmp/tov-build/runtime/tov), PE, DATA (as for tov), SHOTS (screenshot directory,
# default /var/tmp/tov-route), EXTRA_ENV (more variables for the game, e.g. "TOV_LOG=1"). The game keeps running at the end;
# its pid is in /tmp/tov.pid. SKITS=1 also presses BACK (the skit button) in the lower quarter, on the avenue and in the
# mansion, with a screenshot before and during each (skit<N>-a.png / -b.png; issue 49). Needs a fresh save directory (the route starts with New Game): it deletes /var/tmp/tov-save.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
TOV=${TOV:-/var/tmp/tov-build/runtime/tov}
PE=${PE:-/var/tmp/tov-input/x360-jp/default.pe}
DATA=${DATA:-/var/tmp/tov-data/x360-jp}
SHOTS=${SHOTS:-/var/tmp/tov-route}
INPUT=/tmp/tov-input.txt
rm -rf /var/tmp/tov-save "$SHOTS"; mkdir -p "$SHOTS"; : > $INPUT

env TOV_NO_AUDIO=1 TOV_INPUT_FILE=$INPUT TOV_GPU_STALL_SECONDS=10 TOV_SCREENSHOT_REQUEST=/tmp/tov-shot \
    TOV_SCREENSHOT="$SHOTS/f%u.ppm" TOV_SCREENSHOT_FRAME=100 TOV_SCREENSHOT_EVERY=100000 ${EXTRA_ENV:-} \
    nice -n 19 "$TOV" --pe "$PE" --data "$DATA" > "$SHOTS/game.log" 2>&1 &
echo $! > /tmp/tov.pid
P="python3 $HERE/tools/play_live.py --shots $SHOTS"
N=0
skit() {
  [ "${SKITS:-0}" = 1 ] || return 0
  N=$((N + 1))
  $P shot "$SHOTS/skit$N-a.png"; $P tap back; sleep 4; $P shot "$SHOTS/skit$N-b.png"; $P mash 40
}

# Boot, title, New Game by the game's own timing: the title shows after ~2000 frames, then Start / New Game.
sleep 190
# First free roaming (Zaphias lower quarter) to the avenue of the Royal Quarter.
$P walk lup 60; $P mash 90; skit; $P walk lup 45; $P walk "lright lup" 30
$P tap a; $P tap a; $P hold ldown 3
$P walk "lleft ldown" 8; $P walk lleft 20
$P tap a; $P hold a 0.25; $P hold ldown 0.1; sleep 1.5; $P hold a 0.25; $P hold lleft 4
$P walk lleft 30; $P walk lup 25
$P mash 22; $P walk lup 25; $P walk lup 20; $P mash 12; $P walk lup 20; $P mash 30
after_guard() {
  x=$($P pos | tr -d '[],' | awk '{print int($1)}')
  if [ "$x" -lt 11000 ]; then $P hold ldown 3; $P walk "lleft ldown" 8; $P walk lleft 20; fi
  $P tap a; $P hold ldown 1; $P walk lleft 30; $P walk lup 25
  $P walk lup 25; $P mash 22; $P walk lup 25; $P walk lup 20
  $P mash 25; $P mash 25; $P mash 15
  skit
  # Avenue to the mansion gate, garden, front door (arrival scene), side veranda, hall, stairs, door, exit hint.
  timeout 90 $P goto -24925 -33179 --tol 60
  $P hold "lleft lup" 1; $P hold "lleft ldown" 1; $P hold lleft 3; $P hold lup 3; $P hold lup 2.5; $P mash 25
  timeout 60 $P goto -36590 -21700 --tol 200
  $P hold lup 2.5; $P mash 25
  timeout 60 $P goto -36590 -21900 --tol 200
  $P hold "lleft lup" 1.2; $P hold lleft 2
  $P hint lup 8 0.4
  $P hold a 0.2; sleep 1.5; $P hold a 0.2; sleep 1.5; $P hold "lup lright" 1.5; sleep 12
  for i in 1 2 3 4 5 6; do $P tap a; p=$($P pos | tr -d '[],' | awk '{print int($1)}'); [ "$p" != "336" ] && break; done
  for attempt in 1 2 3; do
    $P hold ldown 1.2; $P hold lright 3; $P hold "ldown lright" 1.5; $P hold lright 3; $P hold lup 2.5; $P hold lright 2; $P hold lup 1.5
    $P hold lleft 4; $P hold lright 1.5
    r=$($P hint lleft 20 0.2); echo "$r"; echo "$r" | grep -q HINT && break
  done
  $P hold a 0.2; sleep 3; $P mash 50; sleep 3
  skit
  $P hint ldown 14 0.5
  $P hold a 0.2; sleep 5
  for i in $(seq 1 24); do $P tap a >/dev/null; sleep 1.5; done
}
# The first pass stayed at the city-exit guard (about y -2175) on all three runs of Dec 24: on two of them a second pass,
# started from there, walked on to the mansion; on the third the game was frozen (issue 49, fixed since). Pass again until the player is inside the mansion (y above -1000).
for pass in 1 2 3; do
  after_guard
  y=$($P pos | tr -d '[],' | awk '{print int($2)}')
  [ "$y" -gt -1000 ] && break
done
$P shot "$SHOTS/battle.png"
echo "route done: $SHOTS/battle.png (pid $(cat /tmp/tov.pid))"
