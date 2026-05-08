#!/bin/bash
# test.sh — Test suite for CS 4760 Project 6: Virtual Memory Management
# Author: Cynthia Matsakis
# Run from the project directory on Linux (or WSL): bash test.sh

OSS=./oss
PASS=0
FAIL=0
TMPLOG=$(mktemp /tmp/oss_test_XXXXXX.log)

# ── Colour helpers ────────────────────────────────────────────────────────────
GREEN='\033[0;32m'; RED='\033[0;31m'; YELLOW='\033[0;33m'; NC='\033[0m'
pass()  { echo -e "${GREEN}PASS${NC}  $1"; ((PASS++)); }
fail()  { echo -e "${RED}FAIL${NC}  $1"; ((FAIL++)); }
skip()  { echo -e "${YELLOW}SKIP${NC}  $1 (non-deterministic)"; }

# ── Utilities ─────────────────────────────────────────────────────────────────

# Remove any shared memory / message queue left from a previous (crashed) run.
cleanup_ipc() {
    ipcrm -M 0x47607 2>/dev/null
    ipcrm -Q 0x47608 2>/dev/null
}

# Return the number of IPC objects still allocated for our keys.
leaked_shm() { ipcs -m 2>/dev/null | grep -c "47607"; }
leaked_msg() { ipcs -q 2>/dev/null | grep -c "47608"; }

# Run oss with a hard 25-second wall-clock timeout.
run_oss() { timeout 25 "$OSS" "$@"; }

# ── Test groups ───────────────────────────────────────────────────────────────

test_binaries() {
    echo
    echo "── Build ─────────────────────────────────────────────────────────────"

    if [ -x "$OSS" ] && [ -x ./user ]; then
        pass "oss and user binaries exist and are executable"
    else
        fail "oss or user binary missing / not executable"
    fi
}

test_cli() {
    echo
    echo "── CLI options ───────────────────────────────────────────────────────"

    # -h exits 0 and prints "Usage"
    cleanup_ipc
    out=$("$OSS" -h 2>&1); rc=$?
    if [ $rc -eq 0 ] && echo "$out" | grep -q "Usage"; then
        pass "-h prints usage and exits 0"
    else
        fail "-h (rc=$rc)"
    fi

    # Bad flag exits non-zero
    cleanup_ipc
    "$OSS" -z 2>/dev/null; rc=$?
    if [ $rc -ne 0 ]; then
        pass "Unknown flag exits non-zero"
    else
        fail "Unknown flag should exit non-zero"
    fi

    # -f writes to the named file
    cleanup_ipc
    CUSTOM=$(mktemp /tmp/oss_custom_XXXXXX.log)
    run_oss -n 2 -s 1 -t 2 -i 100 -f "$CUSTOM" >/dev/null 2>&1
    if [ -s "$CUSTOM" ]; then
        pass "-f writes log to custom file"
    else
        fail "-f did not create custom log file"
    fi
    rm -f "$CUSTOM"

    # -n limits total launches
    cleanup_ipc
    run_oss -n 4 -s 2 -t 3 -i 100 -f "$TMPLOG" >/dev/null 2>&1
    count=$(grep -c "oss: Launched user P" "$TMPLOG" 2>/dev/null || echo 0)
    if [ "$count" -eq 4 ]; then
        pass "-n 4 launches exactly 4 processes"
    else
        fail "-n 4: expected 4 launches, got $count"
    fi
}

test_log_content() {
    echo
    echo "── Log content ───────────────────────────────────────────────────────"

    # Run a medium scenario used by most content checks below.
    cleanup_ipc
    run_oss -n 10 -s 5 -t 3 -i 50 -f "$TMPLOG" >/dev/null 2>&1

    # Startup banner
    if grep -q "oss: Started" "$TMPLOG"; then
        pass "Startup banner logged"
    else
        fail "Startup banner missing"
    fi

    # Process launches logged
    if grep -q "oss: Launched user P" "$TMPLOG"; then
        pass "Process launches logged"
    else
        fail "No process launch messages"
    fi

    # Page faults occur (with 10 processes × 16 pages > 64 frames, guaranteed)
    if grep -q "pagefault" "$TMPLOG"; then
        pass "Page faults logged"
    else
        fail "No page faults in log"
    fi

    # FIFO eviction logged
    if grep -q "Clearing frame" "$TMPLOG"; then
        pass "FIFO frame eviction logged (Clearing frame ...)"
    else
        fail "No frame eviction messages"
    fi

    # Read page-hit format
    if grep -q "giving data to P" "$TMPLOG"; then
        pass "Read page-hit: 'giving data to P<n>'"
    else
        fail "Read page-hit format not found"
    fi

    # Write page-hit must say 'to frame', NOT 'to P'
    if grep -q "writing data to P" "$TMPLOG"; then
        fail "Write page-hit still says 'writing data to P' (should be 'to frame')"
    elif grep -q "writing data to frame" "$TMPLOG"; then
        pass "Write page-hit: 'writing data to frame'"
    else
        skip "No write page-hits this run (all writes caused page faults)"
    fi

    # Fault-resolution 'Indicating' message
    if grep -q "Indicating to P" "$TMPLOG"; then
        pass "Page-fault resolution 'Indicating to P...' logged"
    else
        fail "'Indicating to P...' message missing"
    fi

    # Termination with effective access time
    if grep -q "effective_access_time=" "$TMPLOG"; then
        pass "Termination log includes effective_access_time"
    else
        fail "effective_access_time missing from termination log"
    fi

    # Termination includes accesses and faults counts
    if grep -q "accesses=" "$TMPLOG" && grep -q "faults=" "$TMPLOG"; then
        pass "Termination log includes accesses= and faults= counts"
    else
        fail "Per-process accesses/faults counts missing on termination"
    fi

    # Periodic memory layout
    if grep -q "Current memory layout at time" "$TMPLOG"; then
        pass "Periodic memory layout printed"
    else
        fail "No periodic memory layout"
    fi

    # Frame table header in layout
    if grep -q "Occupied.*DirtyBit.*Process.*Page" "$TMPLOG"; then
        pass "Frame table header present in memory layout"
    else
        fail "Frame table header missing"
    fi

    # Page table per process in layout
    if grep -q "page table:" "$TMPLOG"; then
        pass "Per-process page tables printed in layout"
    else
        fail "Per-process page tables missing"
    fi

    # Blocked process list in periodic output
    if grep -q "Blocked processes:" "$TMPLOG"; then
        pass "Blocked process list in periodic output"
    else
        fail "Blocked process list missing from periodic output"
    fi

    # Final statistics block
    if grep -q "Final Statistics" "$TMPLOG" &&
       grep -q "Total memory accesses" "$TMPLOG" &&
       grep -q "Total reads" "$TMPLOG" &&
       grep -q "Total writes" "$TMPLOG" &&
       grep -q "Total page faults" "$TMPLOG" &&
       grep -q "Page fault rate" "$TMPLOG"; then
        pass "Final statistics block complete"
    else
        fail "Final statistics block missing or incomplete"
    fi

    # Page fault rate is a valid percentage (0.00% – 100.00%)
    rate=$(grep "Page fault rate" "$TMPLOG" | grep -oP '[0-9]+\.[0-9]+' | head -1)
    if [ -n "$rate" ]; then
        int_part=${rate%.*}
        if [ "$int_part" -ge 0 ] && [ "$int_part" -le 100 ]; then
            pass "Page fault rate in valid range (${rate}%)"
        else
            fail "Page fault rate out of range: ${rate}%"
        fi
    else
        fail "Page fault rate value not parseable"
    fi
}

test_page_replacement() {
    echo
    echo "── Page replacement behaviour ────────────────────────────────────────"

    cleanup_ipc
    run_oss -n 15 -s 5 -t 5 -i 30 -f "$TMPLOG" >/dev/null 2>&1

    # Soft deadlock detection (single process early in run; very likely)
    if grep -q "Soft deadlock detected" "$TMPLOG"; then
        pass "Soft deadlock detection triggered"
    else
        fail "Soft deadlock never triggered (clock may stall)"
    fi

    # Dirty-bit eviction (runs long enough to be very likely)
    if grep -q "Dirty bit of frame" "$TMPLOG"; then
        pass "Dirty-frame writeback penalty logged"
    else
        skip "No dirty eviction this run (probabilistic — re-run to confirm)"
    fi

    # Reads outnumber writes (80/20 bias in user.c)
    reads=$(grep -c  "requesting read"  "$TMPLOG" 2>/dev/null || echo 0)
    writes=$(grep -c "requesting write" "$TMPLOG" 2>/dev/null || echo 0)
    total=$((reads + writes))
    if [ "$total" -gt 0 ]; then
        # reads should be roughly 4× writes; allow wide margin (2×–10×)
        ratio=$((reads * 10 / total))   # reads as tenths (0–10)
        if [ "$ratio" -ge 6 ] && [ "$ratio" -le 10 ]; then
            pass "Read/write ratio biased toward reads (reads=$reads writes=$writes)"
        else
            fail "Unexpected read/write ratio (reads=$reads writes=$writes)"
        fi
    else
        fail "No memory requests found in log"
    fi
}

test_ipc_cleanup() {
    echo
    echo "── IPC cleanup ───────────────────────────────────────────────────────"

    # Normal exit
    cleanup_ipc
    run_oss -n 3 -s 2 -t 2 -i 100 -f /dev/null >/dev/null 2>&1
    shm=$(leaked_shm); msg=$(leaked_msg)
    if [ "$shm" -eq 0 ] && [ "$msg" -eq 0 ]; then
        pass "No IPC resources leaked after normal exit"
    else
        fail "IPC leaked after normal exit (shm=$shm msg=$msg)"
    fi

    # SIGINT
    cleanup_ipc
    "$OSS" -n 20 -s 5 -t 10 -i 50 -f /dev/null >/dev/null 2>&1 &
    OSS_PID=$!
    sleep 2
    kill -INT $OSS_PID 2>/dev/null
    wait $OSS_PID 2>/dev/null
    sleep 1
    shm=$(leaked_shm); msg=$(leaked_msg)
    if [ "$shm" -eq 0 ] && [ "$msg" -eq 0 ]; then
        pass "No IPC resources leaked after SIGINT"
    else
        fail "IPC leaked after SIGINT (shm=$shm msg=$msg)"
        cleanup_ipc
    fi

    # SIGTERM
    cleanup_ipc
    "$OSS" -n 20 -s 5 -t 10 -i 50 -f /dev/null >/dev/null 2>&1 &
    OSS_PID=$!
    sleep 2
    kill -TERM $OSS_PID 2>/dev/null
    wait $OSS_PID 2>/dev/null
    sleep 1
    shm=$(leaked_shm); msg=$(leaked_msg)
    if [ "$shm" -eq 0 ] && [ "$msg" -eq 0 ]; then
        pass "No IPC resources leaked after SIGTERM"
    else
        fail "IPC leaked after SIGTERM (shm=$shm msg=$msg)"
        cleanup_ipc
    fi
}

# ── Main ──────────────────────────────────────────────────────────────────────

echo "====================================================================="
echo " CS 4760 Project 6 — Virtual Memory Test Suite"
echo "====================================================================="

test_binaries
test_cli
test_log_content
test_page_replacement
test_ipc_cleanup

rm -f "$TMPLOG"

echo
echo "====================================================================="
printf " Results: %d passed, %d failed\n" "$PASS" "$FAIL"
echo "====================================================================="

[ "$FAIL" -eq 0 ]
