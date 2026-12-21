#!/usr/bin/env bash
set -euo pipefail

export POPULATION_UDS="/tmp/cmf-eof-$$.sock"
"$1" &
venue=$!
trap 'kill "$venue" 2>/dev/null || true; wait "$venue" || true' EXIT
for ((attempt=0; attempt<200; ++attempt)); do
    [[ -S "$POPULATION_UDS" ]] && break
    sleep 0.02
done
[[ -S "$POPULATION_UDS" ]]

# With the default lag the three books first appear at the final grid tick.
# Each IOC must finish at +30ms without generating a fresh batch.
output=$(POPULATION_ORDER_EVERY=1 POPULATION_IMPACT_LAMBDA=1e-6 timeout 5s "$2" 2>&1)
if [[ $3 != warn && $3 != error ]]; then
    grep -F 'ticks=3 orders=3 fills=3 cancels=0' <<< "$output"
fi
