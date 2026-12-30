#!/bin/bash
# runs the independent parts of the unit tests side by side
R=${RUN:-/tmp/w.sh}; rc=0; d=$(mktemp -d)
for p in crypto 0 30 80 strangers jitter waits governor; do timeout 60 $R out/karutest.exe unit $p > $d/$p.txt 2>&1 & done; wait
for p in crypto 0 30 80 strangers jitter waits governor; do echo "== $p"; grep -v "gather\|path " $d/$p.txt | { [ "$V" ] && cat || grep -v "^ok"; }; grep -q "^PASSED" $d/$p.txt || rc=1; done; exit $rc
