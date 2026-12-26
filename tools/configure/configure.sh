#!/usr/bin/env bash
# Configures with the answers of CMake's compiler checks from an earlier run
# (tools/ci/cmake_probe_cache.py).
#
# Without stored answers it configures from nothing and stores them. Stored answers may only save
# time, so it then configures again with them and compares what the two would build. If that differs
# it deletes the answers, keeps the folder that was configured from nothing and exits with 3.
#
# usage: configure.sh <answers file> <build folder> <cmake arguments>
set -euo pipefail

answers=$1 build=$2
shift 2
tools=$(dirname "${BASH_SOURCE[0]}")
preload=$answers
if command -v cygpath > /dev/null; then
    preload=$(cygpath -m "$answers")
fi

if [ -s "$answers" ]; then
    exec cmake -C "$preload" -S . -B "$build" "$@"
fi

if command -v python > /dev/null && python --version > /dev/null 2>&1; then py=python; else py=python3; fi
cmake -S . -B "$build" "$@"
"$py" -B "$tools/../ci/cmake_probe_cache.py" "$build/CMakeCache.txt" "$answers"
mv "$build" "$build.fresh"
echo "Configuring again with the stored answers, to compare"
if cmake -C "$preload" -S . -B "$build" "$@" > "$build.log" 2>&1 &&
    "$py" -B "$tools/compare_configures.py" "$build.fresh" "$build"; then
    rm -rf "$build.fresh" "$build.log"
    exit 0
fi
echo "::error::CMake's stored answers change what is built (tools/ci/cmake_probe_cache.py)"
tail -n 20 "$build.log"
rm -rf "$build" "$build.log" "$answers"
mv "$build.fresh" "$build"
exit 3
