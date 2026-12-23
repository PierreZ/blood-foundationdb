#!/usr/bin/env bash
# Shrink a failing bindingtester seed to its minimal number of operations, then print the
# instructions of that minimal test.
#
# Usage: scripts/bisect_bindingtester.sh HARNESS_ARGS... --seed SEED [--all]
# Pass the arguments of the failing run, as scripts/run_bindingtester.sh prints them, without
# the tester name, for example:
#
#   scripts/bisect_bindingtester.sh --num-ops 1000 --api-version 740 --test-name api \
#     --compare python --seed 430534372
#
# The harness cannot bisect concurrent tests (--concurrency above 1). --all also prints the
# PUSH and SWAP instructions. Needs scripts/setup_bindingtester.sh first and a running cluster.
set -euo pipefail

if [[ " $* " != *" --seed "* ]]; then
  echo "usage: $0 HARNESS_ARGS... --seed SEED" >&2
  exit 2
fi
root=$(pwd)
cd "$root/target/foundationdb"
exec "$root/target/bt-venv/bin/python" bindings/bindingtester/bindingtester.py "$@" blood --bisect --print-test
