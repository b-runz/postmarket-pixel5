#!/bin/sh
# H4 60 s transcode benchmark: Venus HEVC decode -> libx264 veryfast
OUT=/home/mainline/h4/run60
rm -rf "$OUT"; mkdir -p "$OUT"
cd /home/mainline/h4 || exit 1

snap_thermal() {  # $1 = output file
  for z in /sys/class/thermal/thermal_zone*; do
    echo "$(basename "$z") $(cat "$z/type") $(cat "$z/temp")"
  done > "$1"
}
snap_cooling() {
  for c in /sys/class/thermal/cooling_device*; do
    echo "$(basename "$c") $(cat "$c/type") state=$(cat "$c/cur_state") max=$(cat "$c/max_state")"
  done > "$1"
}

{
  echo "=== BEFORE $(date -Is) ==="
  echo "uptime: $(cat /proc/uptime)"
  echo "loadavg: $(cat /proc/loadavg)"
  cat /proc/stat > "$OUT/stat.before"
  snap_thermal "$OUT/thermal.before"
  snap_cooling "$OUT/cooling.before"
  grep -iE 'venus' /proc/interrupts > "$OUT/interrupts.before"
  dmesg > "$OUT/dmesg.before"
  wc -l < "$OUT/dmesg.before" > "$OUT/dmesg.count.before"
} > "$OUT/timeline.txt"

# --- samplers (every 2 s: thermal zones + /proc/stat) ---
(
  while [ ! -f "$OUT/stop" ]; do
    echo "== $(date +%s.%N)" >> "$OUT/thermal.during"
    snap_thermal /tmp/_t; cat /tmp/_t >> "$OUT/thermal.during"
    echo "== $(date +%s.%N)" >> "$OUT/stat.during"
    cat /proc/stat >> "$OUT/stat.during"
    sleep 2
  done
) &
SAMP=$!

# --- mid-run top snapshots ---
(
  sleep 10; top -b -n1 > "$OUT/top.t10s.txt"
  sleep 15; top -b -n1 > "$OUT/top.t25s.txt"
  sleep 15; top -b -n1 > "$OUT/top.t40s.txt"
) &

# --- the measured run ---
T0=$(date +%s.%N)
/usr/bin/time -v ffmpeg -hide_banner -y -benchmark \
  -c:v hevc_v4l2m2m -i /home/mainline/hevc-720p-60s.mp4 \
  -c:v libx264 -preset veryfast -crf 23 -pix_fmt yuv420p -an out-60s.mp4 \
  2> "$OUT/run60.stderr"
RC=$?
T1=$(date +%s.%N)
echo "TRANSCODE_EXIT=$RC" >> "$OUT/run60.stderr"
echo "WALL_CLOCK_S=$(echo "$T1 $T0" | awk '{printf "%.3f", $1-$2}')" >> "$OUT/run60.stderr"

touch "$OUT/stop"; wait $SAMP; rm -f "$OUT/stop"

{
  echo "=== AFTER $(date -Is) ==="
  echo "loadavg: $(cat /proc/loadavg)"
  cat /proc/stat > "$OUT/stat.after"
  snap_thermal "$OUT/thermal.after"
  snap_cooling "$OUT/cooling.after"
  grep -iE 'venus' /proc/interrupts > "$OUT/interrupts.after"
  dmesg > "$OUT/dmesg.after"
  wc -l < "$OUT/dmesg.after" > "$OUT/dmesg.count.after"
} >> "$OUT/timeline.txt"

echo "DONE"