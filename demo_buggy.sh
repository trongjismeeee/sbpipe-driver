#!/bin/sh
# demo_buggy.sh - show that the test suite finds real concurrency bugs.
# Loads each deliberately broken variant and runs the tests that must catch it:
#   sbpipe_nolock    : no lock at all        -> T09 + T15 (stress) must FAIL
#   sbpipe_sleeplock : sleeps holding lock   -> T05, T08, T16 must FAIL (hang)
# Exit status 0 when every variant was caught by at least one failing test.
#   sudo ./demo_buggy.sh            (stress 60 s)
#   sudo ./demo_buggy.sh -s 20      (shorter stress)
set -u
STRESS=60
while getopts "s:" o; do
	case $o in s) STRESS=$OPTARG ;; *) exit 2 ;; esac
done
cd "$(dirname "$0")" || exit 2
[ "$(id -u)" = 0 ] || { echo "run as root: sudo $0"; exit 2; }
mkdir -p logs
TS=$(date +%Y%m%d-%H%M%S)
LOG=logs/buggy-$TS.log
caught=0

for m in sbpipe sbpipe_nolock sbpipe_sleeplock; do
	[ -d /sys/module/$m ] && rmmod $m
done

run_variant() {	# run_variant MODULE TESTS...
	mod=$1; shift
	echo "=== variant $mod: tests $*" | tee -a "$LOG"
	insmod ./$mod.ko || { echo "insmod $mod failed" | tee -a "$LOG"; return; }
	sleep 1
	./tests/sbtest -s "$STRESS" -t 10 "$@" 2>&1 | tee logs/.out
	cat logs/.out >> "$LOG"
	if grep -q '^\[FAIL\]' logs/.out; then
		echo ">>> $mod: BUG DETECTED by $(grep '^\[FAIL\]' logs/.out | awk '{print $2}' | tr '\n' ' ')" | tee -a "$LOG"
		caught=$((caught + 1))
	else
		echo ">>> $mod: bug NOT detected" | tee -a "$LOG"
	fi
	rm -f logs/.out
	sleep 1
	rmmod $mod
}

echo "sbpipe-buggy-demo-$TS" > /dev/kmsg
run_variant sbpipe_nolock T09 T15
run_variant sbpipe_sleeplock T05 T08 T16
dmesg | sed -n "/sbpipe-buggy-demo-$TS/,\$p" > logs/dmesg-buggy-$TS.log
echo "--- dmesg" | tee -a "$LOG"
tee -a "$LOG" < logs/dmesg-buggy-$TS.log
echo "Log: $LOG"
if [ $caught -eq 2 ]; then
	echo "RESULT: the test suite detected both deliberately broken drivers"
	exit 0
fi
echo "RESULT: a broken driver was NOT detected"
exit 1
