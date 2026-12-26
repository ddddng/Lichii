#!/bin/bash
# Throwaway: repeats the test step with the old and the new number of shards and jobs.
cd build || exit 1
cpus=$1; rounds=$2; mkdir -p ../measure
python=$(command -v python3 || command -v python)
one() { # name shards jobs round
    cmake -DLICHII_TEST_SHARDS="$2" . > /dev/null 2>&1 || { echo "configure failed"; exit 1; }
    log=../measure/$1-$4.log
    start=$(date +%s.%N)
    ctest --output-on-failure --no-tests=error --parallel "$3" --timeout 600 > "$log" 2>&1; rc=$?
    end=$(date +%s.%N)
    "$python" -c "import sys; print('RESULT %s round %s shards %s jobs %s rc %s wall %.1f' % (*sys.argv[1:6], float(sys.argv[7]) - float(sys.argv[6])))" \
        "$1" "$4" "$2" "$3" "$rc" "$start" "$end" | tee -a ../measure/results.txt
    if [ $rc != 0 ]; then
        grep -E '\*\*\*|Failed|Timeout' "$log" | sort -u | sed "s/^/FAILED $1 $4: /" | tee -a ../measure/results.txt
        grep -nE 'FAILED:|error:|\.cpp:[0-9]+|\.cpp\([0-9]+\)' "$log" | head -40
    fi
}
for i in $(seq "$rounds"); do
    one old 4 "$cpus" "$i"
    one new 16 $((cpus * 2)) "$i-1"
    one new 16 $((cpus * 2)) "$i-2"
    one new 16 $((cpus * 2)) "$i-3"
    [ "$i" -le 2 ] && one more 16 $((cpus * 3)) "$i"
done
cat ../measure/results.txt
