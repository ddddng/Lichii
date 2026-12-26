#!/bin/bash
# Throwaway: repeats one shard on Windows until it crashes or hangs, and prints every thread's stack.
minutes=$1
cd build/src/tests || exit 1
out=$(cygpath -m "$GITHUB_WORKSPACE/measure"); mkdir -p "$out/dumps"
cdb="/c/Program Files (x86)/Windows Kits/10/Debuggers/x64/cdb.exe"; ls -la "$cdb"
key='HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\tests.exe'
MSYS2_ARG_CONV_EXCL='*' reg add "$key" /v DumpFolder /t REG_EXPAND_SZ /d "$(cygpath -w "$out/dumps")" /f
MSYS2_ARG_CONV_EXCL='*' reg add "$key" /v DumpType /t REG_DWORD /d 1 /f
MSYS2_ARG_CONV_EXCL='*' reg add "$key" /v DumpCount /t REG_DWORD /d 20 /f
worker() {
    end=$(( $(date +%s) + minutes * 60 )); n=0
    while [ "$(date +%s)" -lt $end ]; do
        n=$((n + 1)); log="$out/w$1-$n.log"
        ../../bin/tests.exe --order rand --rng-seed 1 --shard-count 16 --shard-index 14 --durations yes > "$log" 2>&1 &
        p=$!; t=0
        while kill -0 $p 2>/dev/null && [ $t -lt 150 ]; do sleep 1; t=$((t + 1)); done
        if kill -0 $p 2>/dev/null; then
            wp=$(cat /proc/$p/winpid)
            echo "HANG worker $1 run $n"
            "$cdb" -pv -p "$wp" -lines -c "lm m tests; ~*kn 50; q" > "$out/hang-w$1-$n.txt" 2>&1
            taskkill //F //PID "$wp" > /dev/null; wait $p
        else
            wait $p; rc=$?
            if [ $rc = 0 ]; then rm "$log"; else echo "worker $1 run $n rc $rc after ${t}s"; fi
        fi
    done
    echo "worker $1: $n runs"
}
for w in $(seq 8); do worker "$w" & done
wait
for d in "$out"/dumps/*.dmp; do
    [ -e "$d" ] && "$cdb" -z "$d" -c "lm m tests; .ecxr; kn 50; ~*kn 50; q" > "$d.txt" 2>&1
done
rm -f "$out"/dumps/*.dmp
cp ../../bin/tests.map "$out/" 2>/dev/null || find "$GITHUB_WORKSPACE/build" -name '*.map' -exec cp {} "$out/" \;
ls -la "$out" "$out/dumps"
