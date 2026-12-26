#!/usr/bin/env bash
set -euo pipefail
time tools/configure/real.sh "$@"
rm -rf "$2"
echo "== with stored answers"
time tools/configure/real.sh "$@"
