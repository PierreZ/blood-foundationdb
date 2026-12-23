#!/usr/bin/env bash
# One-time setup of FoundationDB's bindingtester for the Blood tester.
#
# Usage: scripts/setup_bindingtester.sh [TESTER_BINARY]
# Builds the tester (bindingtester.main) to target/bindingtester-blood unless a binary is
# given, creates a Python venv with the foundationdb package, checks out apple/foundationdb at
# a pinned commit of release-7.4 (main is at API 800) without building it, and registers the
# Blood tester in its known_testers.py. As foundationdb-rs does, the generated Python files
# come from pip. Running it again rebuilds the tester and moves the clone to the pinned commit.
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

# The harness generates the tests, so a moving branch would change what a seed means. Bump
# this commit on purpose, and run the regression seeds with the new one.
harness_commit=2f3b53ad48f59ea7248a8e2f51cec0633915ba31 # release-7.4, 2026-12-23
fdb_dir="$build/foundationdb"
if [ ! -d "$fdb_dir/.git" ]; then
  git init --quiet "$fdb_dir"
  git -C "$fdb_dir" remote add origin https://github.com/apple/foundationdb.git
fi
if [ "$(git -C "$fdb_dir" rev-parse -q --verify HEAD || true)" != "$harness_commit" ]; then
  git -C "$fdb_dir" fetch --quiet --depth 1 origin "$harness_commit"
fi
# Undo the edits below of an earlier setup, then make them again.
git -C "$fdb_dir" checkout --quiet --force "$harness_commit"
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
testers['blood'] = Tester('blood', '$tester', max_int_bits=2040, min_api_version=740, max_api_version=740, threads_enabled=True, types=ALL_TYPES, directory_snapshot_ops_enabled=False)
PY
echo "bindingtester ready in $fdb_dir, tester $tester"
