#!/usr/bin/env bash
# Run FoundationDB's bindingtester against the Blood tester.
#
# Usage: scripts/run_bindingtester.sh [ITERATIONS]
#
# Runs the regression seeds of bindingtester/regression_seeds.txt, then ITERATIONS (default 1)
# rounds of random tests. A failure does not stop the run: its repro command is printed right
# away, and again in the summary. Exits non-zero if any run failed. Needs
# scripts/setup_bindingtester.sh first and a cluster created with
# tenant_mode=optional_experimental (scripts/start-fdb.sh does it).
#
# Each random run draws its seed, and the seed picks its number of operations and, for the
# concurrent tests, its number of machines, so the printed command replays the same test.
# Repro commands are relative to the repository root and work in any checkout after
# scripts/setup_bindingtester.sh. To shrink a failure to its minimal number of operations, pass
# its arguments to scripts/bisect_bindingtester.sh.
#
# Environment:
#   BINDINGTESTER_TESTS  The tests of a round, separated by spaces (default: all of them:
#                        "tuple api api_concurrent tuple_older api_older directory
#                        directory_snapshot directory_concurrent directory_hca"). tuple_older and
#                        api_older run tuple and api at an older API version the seed picks
#                        (#73).
#   BINDINGTESTER_SEED   Base seed. When set, iteration i, test k of a round uses seed
#                        BINDINGTESTER_SEED + 10 * i + k, so the run is reproducible
#                        (concurrent tests still depend on scheduling). Parallel jobs give
#                        each one its own base.
#   BINDINGTESTER_TRACE  Directory. When set, each run writes the harness and tester output and
#                        the FDB client trace files of both processes to its own subdirectory,
#                        and the failed runs are listed in failures.txt. Subdirectories of
#                        passing runs are removed, so only failures are kept.
#   BINDINGTESTER_MAX_FAILURES
#                        Stop after this many failed runs (default 10), so a bug that fails
#                        every seed does not run the whole loop.
#   BINDINGTESTER_TIME_BUDGET
#                        Seconds. When set, no new round starts once the script has run this
#                        long, so a slow CI runner ends with a result instead of hitting the job
#                        time limit.
set -uo pipefail

api=740
# Older API versions the client supports (#73), for tuple_older and api_older: the oldest, 520,
# and the first of each release line since.
older=(520 610 620 630 700 710 720 730)
root=$(pwd)
fdb_dir="$root/target/foundationdb"
if [ ! -x "$root/target/bt-venv/bin/python" ] || [ ! -d "$fdb_dir/bindings/bindingtester" ]; then
  echo "run scripts/setup_bindingtester.sh first" >&2
  exit 1
fi
read -r -a tests <<< "${BINDINGTESTER_TESTS:-tuple api api_concurrent tuple_older api_older directory directory_snapshot directory_concurrent directory_hca}"
max_failures=${BINDINGTESTER_MAX_FAILURES:-10}
trace=""
if [ -n "${BINDINGTESTER_TRACE:-}" ]; then
  mkdir -p "$BINDINGTESTER_TRACE"
  trace=$(cd "$BINDINGTESTER_TRACE" && pwd)
fi

failures=()
runs=0

summary() {
  echo
  echo "$runs bindingtester runs, ${#failures[@]} failed."
  if [ "${#failures[@]}" -ne 0 ]; then
    echo "Failed runs, with the command to reproduce each one from the repository root:"
    printf '  %s\n' "${failures[@]}"
    echo "Shrink a failure with scripts/bisect_bindingtester.sh and the same arguments."
    exit 1
  fi
  exit 0
}

random_seed() {
  od -An -N4 -tu4 /dev/urandom | tr -d ' '
}

# run_test HARNESS_ARGS...
# Runs the harness once against the Blood tester. A seed is drawn here when the arguments have
# none, so every run, a failing one too, has a known seed.
run_test() {
  local args=("$@") test_name="" seed="" i
  for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[i]}" in
      --test-name) test_name="${args[i + 1]}" ;;
      --seed) seed="${args[i + 1]}" ;;
    esac
  done
  if [ -z "$seed" ]; then
    seed=$(random_seed)
    args+=(--seed "$seed")
  fi
  local repro
  repro="(cd target/foundationdb && ../bt-venv/bin/python bindings/bindingtester/bindingtester.py $(printf '%q ' "${args[@]}")blood)"
  runs=$((runs + 1))
  echo "+ $repro"

  local cmd=("$root/target/bt-venv/bin/python" bindings/bindingtester/bindingtester.py "${args[@]}" blood)
  local status logdir=""
  if [ -n "$trace" ]; then
    logdir="$trace/$(printf '%04d' "$runs")-$test_name-$seed"
    mkdir -p "$logdir"
    (cd "$fdb_dir" && FDB_NETWORK_OPTION_TRACE_ENABLE="$logdir" \
      "${cmd[@]}" --enable-client-trace-logging "$logdir") > "$logdir/output.log" 2>&1
    status=$?
    tail -n 3 "$logdir/output.log"
  else
    (cd "$fdb_dir" && "${cmd[@]}")
    status=$?
  fi

  if [ "$status" -ne 0 ]; then
    echo "FAILED (exit $status): $test_name seed $seed"
    echo "Reproduce with: $repro"
    if [ -n "$logdir" ]; then
      echo "$repro" > "$logdir/repro.sh"
      echo "$repro    # logs: $(basename "$logdir")" >> "$trace/failures.txt"
      failures+=("$repro    # logs: $logdir")
    else
      failures+=("$repro")
    fi
    if [ "${#failures[@]}" -ge "$max_failures" ]; then
      echo "Stopping after $max_failures failed runs."
      summary
    fi
  elif [ -n "$logdir" ]; then
    rm -rf "$logdir"
  fi
}

# round_test NAME SEED
# Runs one test of a round. The seed also picks the number of operations, and the number of
# machines of the concurrent tests (the comparison with Python needs a single one).
round_test() {
  local name=$1 seed=$2
  # A multiplicative hash, so that the consecutive seeds of BINDINGTESTER_SEED still spread.
  local h=$((seed * 1103515245 % 4294967296))
  local ops=$((100 + h / 65536 % 1901)) machines=$((2 + h / 2048 % 9)) hca_machines=$((1 + h / 2048 % 10))
  local old=${older[$((h / 256 % ${#older[@]}))]}
  case "$name" in
    tuple) run_test --num-ops "$ops" --api-version $api --test-name tuple --compare python --seed "$seed" ;;
    api) run_test --num-ops "$ops" --api-version $api --test-name api --compare python --seed "$seed" ;;
    tuple_older) run_test --num-ops "$ops" --api-version "$old" --test-name tuple --compare python --seed "$seed" ;;
    api_older) run_test --num-ops "$ops" --api-version "$old" --test-name api --compare python --seed "$seed" ;;
    api_concurrent) run_test --num-ops "$ops" --api-version $api --test-name api --concurrency "$machines" --seed "$seed" ;;
    directory) run_test --num-ops "$ops" --api-version $api --test-name directory --no-directory-snapshot-ops --compare python --seed "$seed" ;;
    directory_snapshot) run_test --num-ops "$ops" --api-version $api --test-name directory --compare python --seed "$seed" ;;
    # Several machines on the same directories: no comparison, the run checks that each one ends.
    directory_concurrent) run_test --num-ops "$ops" --api-version $api --test-name directory --concurrency "$machines" --seed "$seed" ;;
    # Database-level directory operations must retry the conflicts of the other machines.
    directory_hca) run_test --num-ops $((ops / 10)) --api-version $api --test-name directory_hca --concurrency "$hca_machines" --seed "$seed" ;;
  esac
}

for name in "${tests[@]}"; do
  case "$name" in
    tuple | api | api_concurrent | tuple_older | api_older | directory | directory_snapshot | directory_concurrent | directory_hca) ;;
    *)
      echo "unknown test '$name' in BINDINGTESTER_TESTS" >&2
      exit 2
      ;;
  esac
done

# Regression seeds: fixed runs that every run starts with. One run per line, harness arguments
# without the tester name.
while read -r line; do
  case "$line" in '' | '#'*) continue ;; esac
  read -r -a regression <<< "$line"
  run_test "${regression[@]}"
done < "$root/bindingtester/regression_seeds.txt"

iterations=${1-1}
for ((i = 1; i <= iterations; i++)); do
  if [ -n "${BINDINGTESTER_TIME_BUDGET:-}" ] && [ "$SECONDS" -ge "$BINDINGTESTER_TIME_BUDGET" ]; then
    echo "Time budget of ${BINDINGTESTER_TIME_BUDGET}s reached after $((i - 1)) rounds."
    break
  fi
  echo "Running iteration $i"
  for ((k = 0; k < ${#tests[@]}; k++)); do
    if [ -n "${BINDINGTESTER_SEED:-}" ]; then
      seed=$(((BINDINGTESTER_SEED + 10 * i + k) % 4294967296))
    else
      seed=$(random_seed)
    fi
    round_test "${tests[k]}" "$seed"
  done
done

summary
