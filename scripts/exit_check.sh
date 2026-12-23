#!/usr/bin/env bash
# Exit without fdb.stop() while client tracing is on (#68): run checks/exit_without_stop N times
# with the network booted on the main thread, then N times booted from a pool task. Every run
# must exit 0 and close its trace file (a crash at exit leaves it without `</Trace>`).
#
# Usage: scripts/exit_check.sh [N] (default 20). Needs a cluster and libfdb_c, like the tests.
set -euo pipefail

runs=${1:-20}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

blood build exit_without_stop.main -o "$work/exit_without_stop"

failed=0
for boot in main pool; do
    for i in $(seq "$runs"); do
        traces="$work/traces-$boot-$i"
        mkdir -p "$traces"
        status=0
        EXIT_CHECK_BOOT=$boot FDB_NETWORK_OPTION_TRACE_ENABLE=$traces \
            timeout 60 "$work/exit_without_stop" || status=$?
        if [ "$status" -ne 0 ]; then
            echo "boot on $boot, run $i: exit status $status"
            failed=$((failed + 1))
        elif ! grep -q '</Trace>' "$traces"/*.xml; then
            echo "boot on $boot, run $i: the trace file was not closed"
            failed=$((failed + 1))
        fi
    done
done

if [ "$failed" -ne 0 ]; then
    echo "$failed of $((2 * runs)) runs failed"
    exit 1
fi
echo "$((2 * runs)) runs exited cleanly"
