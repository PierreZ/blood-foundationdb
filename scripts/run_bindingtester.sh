#!/usr/bin/env bash
# Run FoundationDB's bindingtester against the Blood tester.
#
# Usage: scripts/run_bindingtester.sh [ITERATIONS]
# Runs the scripted test, then ITERATIONS (default 1) rounds of random tests. A failure does
# not stop the run: its repro command is printed, and again in the summary. Exits non-zero if
# any run failed. Needs scripts/setup_bindingtester.sh first and a cluster created with
# tenant_mode=optional_experimental (scripts/start-fdb.sh does it).
set -uo pipefail

api=740
# Older API versions the client supports (#73), one per iteration in turn: the oldest, 520, and
# the first of each release line since.
older=(520 610 620 630 700 710 720 730)
root=$(pwd)
fdb_dir="$root/target/foundationdb"
python="$root/target/bt-venv/bin/python"
cd "$fdb_dir" || exit 1

failures=()
runs=0

random_seed() {
  od -An -N4 -tu4 /dev/urandom | tr -d ' '
}

run_test() {
  local args=("$@") seed=""
  local i
  for ((i = 0; i < ${#args[@]}; i++)); do
    [ "${args[i]}" = "--seed" ] && seed="${args[i + 1]}"
  done
  if [ -z "$seed" ]; then
    seed=$(random_seed)
    args+=(--seed "$seed")
  fi
  local cmd=("$python" ./bindings/bindingtester/bindingtester.py "${args[@]}")
  local repro
  repro="(cd $(printf '%q' "$fdb_dir") && $(printf '%q ' "${cmd[@]}"))"
  runs=$((runs + 1))
  echo "+ $repro"
  if ! "${cmd[@]}"; then
    echo "FAILED: $repro"
    failures+=("$repro")
  fi
}

# The scripted test is fixed (its seed only picks random keys) and has no Python comparison: it
# checks the results it expects, and UNIT_TESTS runs the client unit tests. Its threads wait on
# each other, so they only pass when the machines really run at the same time.
run_test --api-version $api --test-name scripted blood

START=1
END=${1-1}
for i in $(seq "$START" "$END"); do
  echo "Running iteration $i"
  run_test --num-ops 1000 --api-version $api --test-name tuple --compare python blood
  run_test --num-ops 1000 --api-version $api --test-name api --compare python blood
  # Five machines at once on one database: no comparison, the harness checks they all finish.
  run_test --num-ops 1000 --api-version $api --test-name api --concurrency 5 blood
  old=${older[$(((i - 1) % ${#older[@]}))]}
  run_test --num-ops 1000 --api-version "$old" --test-name tuple --compare python blood
  run_test --num-ops 1000 --api-version "$old" --test-name api --compare python blood
done

echo
echo "$runs bindingtester runs, ${#failures[@]} failed."
if [ "${#failures[@]}" -ne 0 ]; then
  printf '  %s\n' "${failures[@]}"
  exit 1
fi
