#!/bin/sh
# run_all.sh - build sbpipe, run the whole test suite, check dmesg.
# Exit status 0 only if every test passed and dmesg has no oops/BUG/WARNING.
#
#   sudo ./run_all.sh                    full run (60 s stress), correct driver
#   sudo ./run_all.sh -s 120             longer stress test
#   sudo ./run_all.sh -m sbpipe_nolock   run against the buggy no-lock variant
#   sudo ./run_all.sh -n                 do not rebuild
#   sudo ./run_all.sh -q                 quick run: skip the stress test
#
# Logs: logs/run-<time>.log (everything printed) and logs/dmesg-<time>.log
set -u

MOD=sbpipe
STRESS=60
BUILD=1
QUICK=0
while getopts "m:s:nqh" o; do
	case $o in
	m) MOD=$OPTARG ;;
	s) STRESS=$OPTARG ;;
	n) BUILD=0 ;;
	q) QUICK=1 ;;
	*) sed -n '2,12p' "$0"; exit 2 ;;
	esac
done

cd "$(dirname "$0")" || exit 2
if [ "$(id -u)" != 0 ]; then
	echo "run_all.sh must run as root: sudo $0 $*"
	exit 2
fi

# Re-run ourselves with all output copied to the log file.
if [ -z "${SBP_LOGGED:-}" ]; then
	mkdir -p logs
	TS=$(date +%Y%m%d-%H%M%S)
	export SBP_LOGGED=1 SBP_TS=$TS
	rm -f logs/.status
	"$0" "$@" 2>&1 | tee "logs/run-$TS.log"
	st=$(cat logs/.status 2>/dev/null || echo 1)
	rm -f logs/.status
	echo "Log:   logs/run-$TS.log"
	echo "dmesg: logs/dmesg-$TS.log"
	exit "$st"
fi
TS=$SBP_TS

RESULTS=""
FAILS=0
result() {	# result ID PASS|FAIL description
	RESULTS="$RESULTS$1 $2 $3
"
	[ "$2" = PASS ] || FAILS=$((FAILS + 1))
	echo "[$2] $1 $3"
}

unload_all() {
	for m in sbpipe sbpipe_nolock sbpipe_sleeplock; do
		[ -d /sys/module/$m ] && rmmod $m 2>/dev/null
	done
}

load() {	# load [params...]; waits for udev to create the nodes
	insmod "./$MOD.ko" "$@" || return 1
	i=0
	while [ $i -lt 50 ]; do
		[ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] && return 0
		sleep 0.1
		i=$((i + 1))
	done
	return 1
}

echo "=== sbpipe test run $TS ==="
echo "module:   $MOD"
echo "kernel:   $(uname -r)  ($(uname -m))"
echo "cpus:     $(nproc)"
echo "compiler: $(x86_64-linux-gnu-gcc --version 2>/dev/null | head -1 || gcc --version | head -1)"
MARK="sbpipe-test-start-$TS"
echo "$MARK" > /dev/kmsg

# ---- T00 build without warnings ---------------------------------------
if [ $BUILD = 1 ]; then
	echo "--- T00 build (make clean && make)"
	make clean >/dev/null 2>&1
	make > logs/build-$TS.log 2>&1
	bst=$?
	cat logs/build-$TS.log
	# compiler diagnostics look like "file.c:12:3: warning: ..."
	if [ $bst -eq 0 ] && ! grep -qE ': (warning|error):' logs/build-$TS.log; then
		result T00 PASS "build: driver, variants and tests compile with 0 warnings (W=1, -Wall -Wextra -Werror)"
	else
		result T00 FAIL "build has errors or warnings (see logs/build-$TS.log)"
	fi
fi
if [ ! -f "./$MOD.ko" ] || [ ! -x tests/sbtest ]; then
	echo "nothing to test: run make first"
	echo 1 > logs/.status
	exit 1
fi

# ---- load the module ---------------------------------------------------
unload_all
if load; then
	echo "--- loaded $MOD.ko: $(grep sbpipe /proc/devices | tr '\n' ' ')"
	ls -l /dev/sbpipe0 /dev/sbpipe1
else
	result LOAD FAIL "insmod $MOD.ko or /dev/sbpipe[01] creation failed"
	echo 1 > logs/.status
	exit 1
fi
CAP=$(cat /sys/module/$MOD/parameters/capacity)
if [ "$CAP" = 4096 ]; then
	result T01a PASS "capacity module parameter defaults to 4096"
else
	result T01a FAIL "capacity parameter is '$CAP', expected 4096"
fi

# ---- C tests (T01..T13, T15, T16) ------------------------------------
echo "--- C test suite (capacity $CAP)"
if [ $QUICK = 1 ]; then
	SEL="T01 T02 T03 T04 T05 T06 T07 T08 T09 T10 T11 T12 T13 T16"
else
	SEL=""
fi
./tests/sbtest -s "$STRESS" $SEL > logs/.sbtest.out 2>&1
cat logs/.sbtest.out
for id in $(grep -oE '^\[(PASS|FAIL)\] T[0-9]+' logs/.sbtest.out | tr -d '[]' | tr ' ' ':'); do
	st=${id%%:*}; tid=${id##*:}
	desc=$(grep -E "^\[$st\] $tid " logs/.sbtest.out | head -1 | sed -E 's/^\[[A-Z]+\] T[0-9]+ //; s/  \([0-9.]+s\)$//')
	RESULTS="$RESULTS$tid $st $desc
"
	[ "$st" = PASS ] || FAILS=$((FAILS + 1))
done
grep -q '^sbtest:' logs/.sbtest.out || { result SBTEST FAIL "sbtest crashed"; }
rm -f logs/.sbtest.out

# ---- T14 rmmod refused while a file is open, clean unload after ------
echo "--- T14 rmmod while a file is open"
exec 3</dev/sbpipe1
if rmmod $MOD 2>/dev/null; then
	t14="rmmod succeeded while /dev/sbpipe1 was open"
else
	t14=""
	echo "    rmmod refused while open (refcnt $(cat /sys/module/$MOD/refcnt))"
fi
exec 3<&-
if [ -z "$t14" ]; then
	sleep 0.2
	if ! rmmod $MOD; then
		t14="rmmod failed after all files were closed"
	else
		sleep 0.5
		left=""
		[ -e /dev/sbpipe0 ] && left="$left /dev/sbpipe0"
		[ -e /dev/sbpipe1 ] && left="$left /dev/sbpipe1"
		[ -e /sys/class/sbpipe ] && left="$left /sys/class/sbpipe"
		[ -e /sys/module/$MOD ] && left="$left /sys/module/$MOD"
		grep -q ' sbpipe$' /proc/devices && left="$left /proc/devices:sbpipe"
		grep -q "^$MOD " /proc/modules && left="$left /proc/modules:$MOD"
		[ -n "$left" ] && t14="left behind after rmmod:$left"
	fi
fi
if [ -z "$t14" ]; then
	result T14 PASS "(B11) rmmod refused while a file is open; after close it unloads and leaves nothing"
else
	result T14 FAIL "(B11) $t14"
fi

# ---- T17 capacity parameter ------------------------------------------
echo "--- T17 capacity module parameter"
t17=""
if insmod "./$MOD.ko" capacity=10 2>/dev/null; then
	t17="capacity=10 (< 64) was accepted"
	rmmod $MOD
fi
if [ -z "$t17" ] && load capacity=128; then
	c=$(cat /sys/module/$MOD/parameters/capacity)
	[ "$c" = 128 ] || t17="capacity reads $c, expected 128"
	echo "    re-running functional tests with capacity=128"
	./tests/sbtest -c 128 T01 T04 T07 T08 T09 T10 T13 > logs/.sbtest.out 2>&1
	r=$?
	grep -E '^\[(PASS|FAIL)\]|FAIL at|^sbtest:' logs/.sbtest.out
	rm -f logs/.sbtest.out
	[ $r -eq 0 ] || t17="functional tests failed with capacity=128"
	rmmod $MOD
elif [ -z "$t17" ]; then
	t17="insmod capacity=128 failed"
fi
if [ -z "$t17" ]; then
	result T17 PASS "(S3) capacity parameter: 128 works, < 64 rejected"
else
	result T17 FAIL "(S3) $t17"
fi

# ---- T18 dmesg must be clean ------------------------------------------
echo "--- T18 dmesg check"
dmesg | sed -n "/$MARK/,\$p" > logs/dmesg-$TS.log
cat logs/dmesg-$TS.log
BAD='Oops|BUG|WARNING|Call Trace|scheduling while atomic|sleeping function called|blocked for more than|general protection|lockdep|possible recursive locking|circular locking|refcount_t|KASAN|UBSAN|kernel panic'
if grep -qE "$BAD" logs/dmesg-$TS.log; then
	result T18 FAIL "(C3) dmesg contains:"
	grep -E "$BAD" logs/dmesg-$TS.log | head -20
else
	result T18 PASS "(C3) dmesg has no oops, BUG or WARNING during the whole run"
fi

echo
echo "=================== SUMMARY ($MOD) ==================="
printf "%s" "$RESULTS" | sed 's/^/  /'
TOTAL=$(printf "%s" "$RESULTS" | grep -c .)
echo "  total $TOTAL, passed $((TOTAL - FAILS)), failed $FAILS"
if [ $FAILS -eq 0 ]; then
	echo "ALL TESTS PASSED"
	echo 0 > logs/.status
else
	echo "SOME TESTS FAILED"
	echo 1 > logs/.status
fi
