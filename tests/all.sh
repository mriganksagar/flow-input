#!/usr/bin/env bash
# Runs tests/run.sh for all four edges at once.
d=$(dirname "$0"); o=$(mktemp -d); rc=0; pids=()
for e in right left top bottom; do "$d/run.sh" "$1" "$2" $e >"$o/$e" 2>&1 & pids+=($!); done
for p in "${pids[@]}"; do wait "$p" || rc=1; done
cat "$o"/{right,left,top,bottom}; rm -r "$o"; exit $rc
