#!/usr/bin/env bash
# Start a throwaway single-process FoundationDB cluster for the tests and examples.
#
# Usage: scripts/start-fdb.sh [DIR]
# Writes DIR/fdb.cluster (DIR defaults to .fdb), starts fdbserver in the background, configures a
# new in-memory database the first time, and waits until it is available. Prints the export line
# for FDB_CLUSTER_FILE, which the client and fdbcli read.
set -euo pipefail

dir=${1:-.fdb}
port=${FDB_PORT:-4500}
mkdir -p "$dir/data" "$dir/logs"
dir=$(cd "$dir" && pwd)
cluster="$dir/fdb.cluster"
fresh=0
if [ ! -f "$cluster" ]; then
  echo "test:test@127.0.0.1:$port" > "$cluster"
  fresh=1
fi

# setsid keeps fdbserver out of the caller's session; macOS has no setsid, nohup alone does.
detach=(nohup)
if command -v setsid >/dev/null 2>&1; then
  detach=(setsid nohup)
fi
if ! fdbcli -C "$cluster" --exec status --timeout 3 >/dev/null 2>&1; then
  "${detach[@]}" fdbserver -p "127.0.0.1:$port" -C "$cluster" -d "$dir/data" -L "$dir/logs" \
    > "$dir/fdbserver.out" 2>&1 < /dev/null &
fi

if [ "$fresh" = 1 ]; then
  fdbcli -C "$cluster" --exec 'configure new single memory tenant_mode=optional_experimental' --timeout 60 >&2
fi

for _ in $(seq 1 60); do
  if fdbcli -C "$cluster" --exec status --timeout 3 2>/dev/null | grep -q 'Healthy'; then
    echo "export FDB_CLUSTER_FILE=$cluster"
    exit 0
  fi
  sleep 1
done
echo "FoundationDB did not become available; see $dir/logs" >&2
exit 1
