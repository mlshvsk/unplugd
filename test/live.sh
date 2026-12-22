#!/bin/bash
# About 20 s on a real port. Needs the service running. Run: ./test/live.sh [PORT]
cd "$(dirname "$0")/.." || exit 1
P=build/unplugd; N=${1:-3}; bad=0
try() { local want=$1; shift; local got; got=$($P "$@" --port "$N" 2>&1); echo "$(date +%T) $* -> $got"; [ "$got" = "$want" ] || bad=1; }
try on on; try off off; sleep 4; try off status
try on on; sleep 3; try on status
try off off 4; sleep 8; try on status
try off toggle; sleep 2; try on toggle
[ $bad = 0 ] && echo "ALL AS EXPECTED" || echo "SOMETHING DIFFERED"; exit $bad
