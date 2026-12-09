#!/bin/sh
# Recurring-incident scenario for the learned-rules experiments (run as qnxuser on the target by
# scripts\run-learning.ps1; config/memgov-learned.conf classifies the programs).
#
#   burst-scenario.sh <iterations> <filler_mib> <donor_tiles> <burst_mib> [gap_s] [first_iteration]
#
# hmi-app holds <filler_mib> for the whole run. Each iteration starts two cooperative tile services
# (map-tiles, media-thumbs) that fill a <donor_tiles> MiB cache, serve a short busy phase and stay
# idle with the cache declared reclaimable; 10 s later map-updater starts and, 2 s after its start,
# jumps to <burst_mib> for 12 s. Without help the burst drives free RAM below memgov's LOW threshold.
# Every line printed with @@E is an iteration marker; @@R is map-updater's last counter line.
N=${1:-8}
FILL=${2:-3000}
TILES=${3:-384}
BURST=${4:-1024}
GAP=${5:-20}
FIRST=${6:-1}
cd "$HOME/memgov-demo" || exit 1
LOG=/data/home/qnxuser/learn-logs
mkdir -p "$LOG"
./hmi-app --pattern steady --base-mib "$FILL" --seconds 100000 > "$LOG/hmi.log" 2>&1 &
HMI=$!
sleep 8
i=$FIRST
LAST=$((FIRST + N - 1))
while [ "$i" -le "$LAST" ]; do
    ./map-tiles --policy adaptive --phase-s 0 --period-s 3600 --cycles 2 --lead-s 1 --busy-s 2 --tiles "$TILES" --rate 10 --seed "$i" > "$LOG/tiles-$i.log" 2>&1 &
    T1=$!
    ./media-thumbs --policy adaptive --phase-s 0 --period-s 3600 --cycles 2 --lead-s 1 --busy-s 2 --tiles "$TILES" --rate 10 --seed $((i + 100)) > "$LOG/thumbs-$i.log" 2>&1 &
    T2=$!
    sleep 10
    echo "@@E iteration=$i burst_start"
    ./map-updater --pattern step --base-mib 16 --peak-mib "$BURST" --start-s 2 --hold-s 12 --seconds 18 > "$LOG/burst-$i.log" 2>&1
    echo "@@R iteration=$i $(grep '^@@M' "$LOG/burst-$i.log" | tail -1)"
    kill "$T1" "$T2" 2>/dev/null
    wait "$T1" "$T2" 2>/dev/null
    sleep "$GAP"
    i=$((i + 1))
done
kill "$HMI" 2>/dev/null
wait "$HMI" 2>/dev/null
echo "@@E done"
