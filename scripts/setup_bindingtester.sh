#!/usr/bin/env bash
# One-time setup of FoundationDB's bindingtester for the Blood tester.
#
# Usage: scripts/setup_bindingtester.sh [TESTER_BINARY]
# Builds the tester (bindingtester.main) to target/bindingtester-blood unless a binary is
# given, creates a Python venv with the foundationdb package, clones apple/foundationdb at
# release-7.4 (main is at API 800) without building it, and registers the Blood tester in
# its known_testers.py. As foundationdb-rs does, the generated Python files come from pip.
set -euo pipefail

root=$(pwd)
build="$root/target"
mkdir -p "$build"
tester=${1:-$build/bindingtester-blood}
if [ "$#" -eq 0 ]; then
  blood build bindingtester.main -o "$tester"
fi
tester=$(cd "$(dirname "$tester")" && pwd)/$(basename "$tester")

venv="$build/bt-venv"
if [ ! -d "$venv" ]; then
  python3 -m venv "$venv"
fi
"$venv/bin/pip" install --quiet foundationdb==7.4.6
site=$("$venv/bin/python" -c 'import os, fdb; print(os.path.dirname(fdb.__file__))')

fdb_dir="$build/foundationdb"
if [ ! -d "$fdb_dir" ]; then
  git clone --depth 1 -b release-7.4 https://github.com/apple/foundationdb.git "$fdb_dir"
fi
cp "$site/fdboptions.py" "$fdb_dir/bindings/python/fdb/fdboptions.py"
cat > "$fdb_dir/bindings/python/fdb/apiversion.py" <<'PY'
LATEST_API_VERSION = 740
FDB_VERSION = '7.4.6'
PY

known="$fdb_dir/bindings/bindingtester/known_testers.py"
sed -i.bak '/^testers\[.blood.\]/d' "$known"
# Keyword arguments: release-7.4 has a tenants_enabled argument the others lack. Capabilities
# widen as the bindingtester stages of the repository land.
cat >> "$known" <<PY
testers['blood'] = Tester('blood', '$tester', max_int_bits=2040, min_api_version=740, max_api_version=740, threads_enabled=False, types=COMMON_TYPES, directory_snapshot_ops_enabled=False)
PY
echo "bindingtester ready in $fdb_dir, tester $tester"
