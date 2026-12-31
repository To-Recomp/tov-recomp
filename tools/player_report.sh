#!/bin/sh
# Collects, on a player's Linux machine, what a "slow" or "wrong colours" report needs: the machine, the display's colour
# settings, two runs of the installed game with TOV_GPU_STATS (the session's own video driver, then X11), the processor
# and graphics clocks and the busiest threads meanwhile, and the game's own frame (taken before the desktop touches it).
#
#   sh player_report.sh [out dir, default ~/tov-report]
#
# Play in each run until the slow place is on screen, stay there half a minute, then quit the game (F1 > Quit).
# TOV_START and TOV_DATA override the search for the installed launcher script and the prepared data folder.
# The report holds pictures of the game: it is for the player and the developer, never for a repository.
out=${1:-$HOME/tov-report}
start=${TOV_START:-$(find "$HOME" -type f -name tov-start -perm -u+x -printf '%T@ %p\n' 2>/dev/null | sort -rn | head -n 1 | cut -d' ' -f2-)}
if [ -n "$TOV_DATA" ]; then
    data=$TOV_DATA
else
    bin=$(find "$HOME" -type f -path '*/bin/tov' -printf '%T@ %p\n' 2>/dev/null | sort -rn | head -n 1 | cut -d' ' -f2-)
    data=${bin%/bin/tov}
fi
[ -x "$start" ] && [ -x "$data/bin/tov" ] || { echo "installed game not found: set TOV_START=.../tov-start and TOV_DATA=.../data" >&2; exit 1; }
mkdir -p "$out"

has() { command -v "$1" >/dev/null 2>&1; }
{
    echo "== system"; uname -r; grep PRETTY_NAME /etc/os-release; echo "session: $XDG_SESSION_TYPE $XDG_CURRENT_DESKTOP"
    echo "== processor"; grep -m1 'model name' /proc/cpuinfo; nproc
    echo "== memory"; free -h
    echo "== power"; has powerprofilesctl && powerprofilesctl get; cat /sys/class/power_supply/*/online /sys/class/power_supply/*/status 2>/dev/null
    echo "== graphics"; has lspci && lspci -nnk | grep -A3 -E 'VGA|3D|Display'; has vulkaninfo && vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|driverInfo|apiVersion'
    echo "== display colours"
    has gsettings && gsettings get org.gnome.settings-daemon.plugins.color night-light-enabled
    has gdbus && gdbus call --session --dest org.gnome.Mutter.DisplayConfig --object-path /org/gnome/Mutter/DisplayConfig \
        --method org.gnome.Mutter.DisplayConfig.GetCurrentState 2>/dev/null
    echo "== install"; echo "$start"; echo "$data"; cat "$data"/*.toml 2>/dev/null
} > "$out/system.txt" 2>&1

# run <name> [VAR=value...]
run() {
    name=$1; shift
    echo
    echo "Run '$name': play until the slow place, stay there 30 s, then quit (F1 > Quit)."
    env "$@" TOV_GPU_STATS=1 TOV_SCREENSHOT="$out/$name.ppm" TOV_SCREENSHOT_EVERY=300 "$start" --data "$data" > "$out/$name.log" 2>&1 &
    pid=$!
    while sleep 10 && kill -0 "$pid" 2>/dev/null; do
        date +%T
        awk '/cpu MHz/ { s += $4; n++ } END { if (n) printf "processor %.0f MHz\n", s / n }' /proc/cpuinfo
        for f in /sys/class/drm/card*/gt_act_freq_mhz; do [ -r "$f" ] && echo "graphics $(cat "$f") MHz"; done
        top -H -b -n 1 -p "$pid" 2>/dev/null | sed -n '7,15p'
    done > "$out/$name.load.txt"
    wait "$pid"
}
run session
run x11 SDL_VIDEODRIVER=x11

echo
echo "Report written to $out"
