#!/usr/bin/env bash
# Run sanitizers/stress.c, a stress program over the C layer alone, under AddressSanitizer and
# UndefinedBehaviorSanitizer (#79): threads, watches, waits given up at random, a database shared and closed by every thread (#82), then the end of
# the process with and without bfdb_stop, the network booted on the main thread or another one,
# client tracing off and on. Exiting without stop with tracing on is what fails when the exit
# hook of #68 is missing.
#
# Usage: scripts/sanitizer_check.sh [THREADS] [WAITS] (default 8 and 1000 waits per thread).
# Needs a cluster and libfdb_c, like the tests, and a clang with its sanitizer runtimes (CC,
# default clang: the one of `nix develop` has them).
set -euo pipefail

threads=${1:-8}
waits=${2:-1000}
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -g -O1 -fno-omit-frame-pointer \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I"$root/fdb/c" "$root/fdb/c/fdb_blood.c" "$root/sanitizers/stress.c" \
    -ldl -lpthread -o "$work/stress"

export ASAN_OPTIONS=malloc_context_size=255:detect_leaks=1
export LSAN_OPTIONS=suppressions=$root/sanitizers/lsan.supp
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1

failed=0
runs=0
for tracing in off on; do
    for end in stop exit; do
        for boot in main thread; do
            runs=$((runs + 1))
            traces="$work/traces-$tracing-$end-$boot"
            mkdir -p "$traces"
            status=0
            if [ "$tracing" = on ]; then
                FDB_NETWORK_OPTION_TRACE_ENABLE=$traces \
                    timeout 300 "$work/stress" "$threads" "$waits" "$end" "$boot" || status=$?
            else
                timeout 300 "$work/stress" "$threads" "$waits" "$end" "$boot" || status=$?
            fi
            if [ "$status" -ne 0 ]; then
                echo "tracing $tracing, $end, boot on $boot: exit status $status"
                failed=$((failed + 1))
            else
                echo "tracing $tracing, $end, boot on $boot: clean"
            fi
        done
    done
done

if [ "$failed" -ne 0 ]; then
    echo "$failed of $runs runs failed"
    exit 1
fi
echo "$runs runs clean under ASan and UBSan"
