#!/usr/bin/env bash
# The rules of boot and stop on a real cluster (#72), and network options at boot (#83): run checks/boot_stop once per case, each
# in a process of its own (boot and stop are process-wide, and stop is final). Every run must
# exit 0 within its timeout: a wait that hangs after stop is a failure too.
#
# Usage: scripts/boot_check.sh. Needs a cluster and libfdb_c, like the tests.
set -euo pipefail

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

blood build boot_stop.main -o "$work/boot_stop"

failed=0
run() {
    local case=$1
    shift
    local status=0
    env "$@" BOOT_CHECK_CASE="$case" timeout 60 "$work/boot_stop" || status=$?
    if [ "$status" -ne 0 ]; then
        echo "$case: exit status $status"
        failed=$((failed + 1))
    else
        echo "$case: ok"
    fi
}

run failed-boot FDB_NETWORK_OPTION_EXTERNAL_CLIENT_LIBRARY=/nonexistent/libfdb_c.so
run other-version
run unsupported-version
run restart
run wait-after-stop
run bad-option
run failed-boot-options FDB_NETWORK_OPTION_EXTERNAL_CLIENT_LIBRARY=/nonexistent/libfdb_c.so

# Network options through the API (#83): the trace file must exist once the program stopped.
mkdir "$work/trace"
run network-options BOOT_CHECK_TRACE_DIR="$work/trace"
if ! ls "$work/trace"/trace.*boot_stop*.json >/dev/null 2>&1; then
    echo "network-options: no JSON trace file in the trace directory:"
    ls -la "$work/trace"
    failed=$((failed + 1))
else
    echo "network-options: trace file found"
fi

if [ "$failed" -ne 0 ]; then
    echo "$failed cases failed"
    exit 1
fi
echo "every case holds"
