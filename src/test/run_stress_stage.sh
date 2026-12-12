#!/usr/bin/env bash
# Run one stress stage against a fresh server on this host and sample
# server resources while it runs. Usage:
#   run_stress_stage.sh <name> <connections> <active> <rooms> <duration> <ramp>
# Extra generator processes can be added by the caller for counts one
# host cannot hold; see README-stress.md.
set -u
cd "$(dirname "$0")/../.."
NAME=$1; CONN=$2; ACTIVE=$3; ROOMS=$4; DUR=$5; RAMP=$6
pkill -x server_app 2>/dev/null; sleep 1
ulimit -n 65536
./build/src/server/server_app > "/tmp/stress_${NAME}_server.log" 2>&1 &
SRV=$!
sleep 1
(
  while kill -0 "$SRV" 2>/dev/null; do
    ps -o etimes=,pcpu=,rss=,nlwp= -p "$SRV" | \
      awk -v t="$(date +%T)" '{printf "[monitor %s] elapsed=%ss cpu=%s%% rss=%sKB threads=%s ", t,$1,$2,$3,$4}'
    echo "fds=$(ls /proc/$SRV/fd 2>/dev/null | wc -l) established=$(ss -tn state established '( sport = :8888 )' | tail -n +2 | wc -l)"
    sleep 5
  done
) > "/tmp/stress_${NAME}_monitor.log" 2>&1 &
MON=$!
./build/src/test/stress_test --host 127.0.0.1 --connections "$CONN" \
  --active "$ACTIVE" --rooms "$ROOMS" --duration "$DUR" --ramp "$RAMP" \
  --rounds 7 --chat-interval 10 --list-interval 5
echo "generator_exit=$?"
kill "$MON" 2>/dev/null
echo "--- server monitor (tail) ---"
tail -6 "/tmp/stress_${NAME}_monitor.log"
echo "--- server log size ---"
ls -lh "/tmp/stress_${NAME}_server.log"
grep -c "Accept failed" "/tmp/stress_${NAME}_server.log" || true
kill "$SRV" 2>/dev/null
