#!/usr/bin/env bash
# A workload that reaches past the simulator must not compile (#41): `fdb.sim.Simulation` gives
# a stage the simulator's clock and randomness and no task pool, file system, network or host
# clock. Each case adds a probe to the sims package that the `Increment` workload calls, and
# `blood check` must refuse it (service_wiring). The probe is removed afterwards.
#
# Usage: scripts/sim_refusal_check.sh
set -euo pipefail

probe=sims/refusal_probe.blood
backup=$(mktemp)
cp sims/increment.blood "$backup"
restore() {
    cp "$backup" sims/increment.blood
    rm -f "$probe" "$backup"
}
trap restore EXIT

failed=0
# insert BODY: write the probe and call it from the Increment workload's setup stage.
insert() {
    printf 'namespace sims\n\npriv fn refusal_probe() needs { fdb.sim.Host } {\n%s\n}\n' "$1" > "$probe"
    cp "$backup" sims/increment.blood
    sed -i.orig 's/^priv fn increment_setup(db: fdb.Database) -> i32 needs { fdb.Sys, fdb.sim.Host } fails { fdb.Error } {$/&\n    refusal_probe()/' sims/increment.blood
    rm -f sims/increment.blood.orig
    grep -q 'refusal_probe()' sims/increment.blood
}

expect_refused() {
    local case=$1 body=$2
    if ! insert "$body"; then
        echo "$case: could not insert the probe"
        failed=$((failed + 1))
        return
    fi
    local out status=0
    out=$(blood check 2>&1) || status=$?
    if [ "$status" -ne 0 ] && grep -q 'service_wiring' <<< "$out"; then
        echo "$case: refused"
    else
        echo "$case: NOT refused (status $status)"
        echo "$out" | tail -5
        failed=$((failed + 1))
    fi
}

expect_refused "task pool" '    std.tasks.parallel_for(2) { _ => () }'
expect_refused "file system" '    let _ = std.sys.Fs.read_text("/etc/hostname") ?? ""'
expect_refused "host clock" '    provide { std.sys.Clock.Live } { let _ = std.sys.Clock.now() }'
expect_refused "host stdio" '    std.sys.Stdio.eprintln("hello")'

# And the probe that only uses the simulator compiles: the cases fail for what they reach.
expect_compiles() {
    if insert "$1" && blood check > /dev/null 2>&1; then
        echo "simulator only: compiles"
    else
        echo "simulator only: REFUSED"
        blood check 2>&1 | tail -5
        failed=$((failed + 1))
    fi
}
expect_compiles '    fdb.sim.trace(.Info, "Probe", [])'

if [ "$failed" -ne 0 ]; then
    echo "$failed case(s) failed"
    exit 1
fi
