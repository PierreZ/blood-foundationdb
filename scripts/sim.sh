#!/usr/bin/env bash
# Run the Blood workloads of sims/ in FoundationDB's simulator (#41).
#
# Usage: scripts/sim.sh [SEEDS] [TEST_FILE...]
#
# Builds the workload library (target/sims/libfdb_sims.so), then runs every test file (default:
# sims/test_files/*.toml) with SEEDS seeds (default 3), SIM_SEED_BASE (default 1) and up. A run
# fails when fdbserver exits with an error, when its output does not say "0 tests failed", or
# when a trace file holds a Severity 40 event. Then the first seed of each file runs again, and
# both runs must give the same unseed: the run is a function of its seed.
#
# The files of sims/test_files/must_fail/ (run when no file is named) must fail instead: with a
# BloodWorkloadTrap event, an exit status below 128 and no Crash event.
#
# fdbserver and the libfdb_c that the workload loads must come from the same build (7.4.6 or
# newer): the dev shell provides both, from one overlay release. Each run gets its own directory
# under target/sim-runs (fdbserver writes its data and traces to the working directory); the
# directories of the runs that passed are removed, unless SIM_KEEP=1.
set -euo pipefail

seeds=${1:-3}
shift || true
base=${SIM_SEED_BASE:-1}
root=$(pwd)
must_fail=()
if [ "$#" -gt 0 ]; then
    files=("$@")
else
    files=(sims/test_files/*.toml)
    must_fail=(sims/test_files/must_fail/*.toml)
fi

mkdir -p target/sims
blood build sims --emit cdylib -o target/sims/libfdb_sims.so

runs="$root/target/sim-runs"
mkdir -p "$runs"

# run FILE SEED DIR: run one simulation in DIR, print its unseed; non-zero when it failed.
run() {
    local file=$1 seed=$2 dir=$3
    rm -rf "$dir"
    mkdir -p "$dir"
    ln -s "$root/target" "$dir/target"
    local status=0
    (cd "$dir" && timeout 1200 fdbserver -r simulation -f "$root/$file" -b off -s "$seed" > out.txt 2>&1) || status=$?
    local unseed
    unseed=$(sed -n 's/^Unseed: //p' "$dir/out.txt")
    echo "$unseed"
    if [ "$status" -ne 0 ]; then
        echo "  exit status $status" >&2
        return 1
    fi
    if ! grep -q " 0 tests failed" "$dir/out.txt"; then
        grep "tests failed" "$dir/out.txt" >&2 || echo "  no test result" >&2
        return 1
    fi
    if grep -l 'Severity="40"' "$dir"/trace*.xml > /dev/null 2>&1; then
        grep -ho 'Severity="40".*Type="[A-Za-z]*"' "$dir"/trace*.xml | sed 's/.*Type=/  Severity 40: /' | sort | uniq -c >&2
        return 1
    fi
}

failed=0
for file in "${files[@]}"; do
    name=$(basename "$file" .toml)
    for ((i = 0; i < seeds; i++)); do
        seed=$((base + i))
        dir="$runs/$name-$seed"
        start=$SECONDS
        passed=0
        if unseed=$(run "$file" "$seed" "$dir"); then
            echo "$name seed $seed: ok (unseed $unseed, $((SECONDS - start)) s)"
            passed=1
        else
            echo "$name seed $seed: FAILED, see $dir; replay: (cd $dir && fdbserver -r simulation -f $root/$file -b off -s $seed)"
            failed=$((failed + 1))
            continue
        fi
        if [ "$i" -eq 0 ]; then
            again=$(run "$file" "$seed" "$dir-again" || true)
            if [ "$again" != "$unseed" ]; then
                echo "$name seed $seed: NOT DETERMINISTIC (unseed $unseed, then $again)"
                failed=$((failed + 1))
                passed=0
            else
                rm -rf "$dir-again"
            fi
        fi
        if [ "$passed" -eq 1 ] && [ "${SIM_KEEP:-0}" != 1 ]; then
            rm -rf "$dir"
        fi
    done
done

for file in "${must_fail[@]}"; do
    name=$(basename "$file" .toml)
    for ((i = 0; i < seeds; i++)); do
        seed=$((base + i))
        dir="$runs/must-fail-$name-$seed"
        rm -rf "$dir"
        mkdir -p "$dir"
        ln -s "$root/target" "$dir/target"
        status=0
        (cd "$dir" && timeout 1200 fdbserver -r simulation -f "$root/$file" -b off -s "$seed" > out.txt 2>&1) || status=$?
        if [ "$status" -ne 0 ] && [ "$status" -lt 128 ] &&
            grep -q 'Type="BloodWorkloadTrap"' "$dir"/trace*.xml &&
            ! grep -q 'Type="Crash"' "$dir"/trace*.xml; then
            echo "$name seed $seed: failed as expected"
            if [ "${SIM_KEEP:-0}" != 1 ]; then
                rm -rf "$dir"
            fi
        else
            echo "$name seed $seed: did NOT fail as expected (exit status $status), see $dir"
            failed=$((failed + 1))
        fi
    done
done

if [ "$failed" -ne 0 ]; then
    echo "$failed simulation run(s) failed"
    exit 1
fi
echo "every simulation run passed"
