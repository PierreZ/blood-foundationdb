#!/usr/bin/env bash
# Run out of file descriptors (#71): run checks/descriptor_exhaustion N times with a descriptor
# limit too low for one signal and one poller per parked wait. Waits that get no descriptor must
# block instead of failing, so every run must commit all of its transactions.
#
# Usage: scripts/descriptor_check.sh [N] [LIMIT] (defaults 5 and 18). Needs a cluster and
# libfdb_c, like the tests.
set -euo pipefail

runs=${1:-5}
limit=${2:-18}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

blood build descriptor_exhaustion.main -o "$work/descriptor_exhaustion"

failed=0
for i in $(seq "$runs"); do
    status=0
    (ulimit -n "$limit" && timeout 300 "$work/descriptor_exhaustion") || status=$?
    if [ "$status" -ne 0 ]; then
        echo "run $i with at most $limit descriptors: exit status $status"
        failed=$((failed + 1))
    fi
done

if [ "$failed" -ne 0 ]; then
    echo "$failed of $runs runs failed"
    exit 1
fi
echo "$runs runs committed every transaction with at most $limit descriptors"
