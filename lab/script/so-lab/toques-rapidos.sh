#!/bin/bash
# toques-rapidos.sh [SECONDS]: one run of Z-A on the iPhone with a 320x180 capture of each frame (so-lab/shots-rapidas.patch,
# shot_every=1, 0.1 s at 10 fps), to make the tap script faster (Fernando, 2026-11-04: "ele parece que ainda demora mais
# do que precisaria"). The app on the phone must have the patch. Out: ~/Documents/ScarletNX/lab/sw/rapidos-<time>/ (shots/, toques.txt,
# video.mp4). The ini of the game gets back its lines at the end.
set -u
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1
gid=0100F43008C44000 secs=${1:-240}
ini="Library/scarletnx/config/recompiled/$gid/$gid.ini"
glog="Library/scarletnx/state/recompiled/$gid/$gid.log"
O=$HOME/Documents/ScarletNX/lab/sw/rapidos-$(date +%H%M%S); mkdir -p "$O/shots"
pd=shots-$(date +%H%M%S)   # in Documents, the cwd of the app (apple.m)
afc() { limite "${T:-60}" afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- "$@"; }

phone_get "$ini" "$O/ini.antes" || { echo "no ini"; exit 1; }
grep -v -E '^(shot|shot_every)=' "$O/ini.antes" | awk -v s="shot=$pd/f" '{print} /^press_len=/ {print s; print "shot_every=1"}' > "$O/ini.run"
grep -q '^shot_every=1' "$O/ini.run" || { echo "no press_len= line in the ini"; exit 1; }
afc mkdir "Documents/$pd" > /dev/null 2>&1
phone_put "$O/ini.run" "$ini" || { echo "no put of the ini"; exit 1; }
printf '[ 0.00] marker of the fast-shots run\n' > "$O/vazio.log"; phone_put "$O/vazio.log" "$glog"
printf '%s\n' "$gid" > "$O/autorun.txt"; phone_put "$O/autorun.txt" Documents/autorun.txt || { echo "no autorun"; exit 1; }
limite 90 xcrun devicectl device process launch --terminate-existing --device "$UDID" "$BUNDLE" > "$O/launch.log" 2>&1
t0=$(date +%s)
while [ $(( $(date +%s) - t0 )) -lt "$secs" ]; do
    sleep 10
    limite 30 xcrun devicectl device info processes --device "$UDID" 2>/dev/null | grep -qi 'scarletnx.app/scarletnx' || { echo "the app ended after $(( $(date +%s) - t0 )) s"; break; }
done
pid=$(limite 30 xcrun devicectl device info processes --device "$UDID" 2>/dev/null | grep -i 'scarletnx.app/scarletnx' | awk '{print $1; exit}')
[ -n "$pid" ] && limite 30 xcrun devicectl device process terminate --device "$UDID" --pid "$pid" > /dev/null 2>&1
phone_put "$O/ini.antes" "$ini" || echo "THE INI DID NOT GO BACK: put $O/ini.antes to $ini"
phone_get "$glog" "$O/game.log"
T=1800 afc get -rf "Documents/$pd" "$O/shots" > "$O/get.log" 2>&1 || echo "the shots did not all come (get.log)"
n=$(find "$O/shots" -name '*.ppm' | wc -l | tr -d ' ')
echo "$n shots in $O/shots"
[ "$n" -gt 0 ] && T=600 afc rm "Documents/$pd" > /dev/null 2>&1   # 170 KB each, they stay on the phone only if the get failed
python3 -I "$HOME/Documents/ScarletNX/lab/script/so-lab/toques_rapidos.py" "$O" | tee "$O/toques.txt"
