#!/usr/bin/env bash
# Builds the simulator and checks it against every reference run in validation/.
set -e
cd "$(dirname "$0")"
make -s
mkdir -p test_out
pass=0; fail=0
for ref in validation/*.txt; do
  name=$(basename "$ref")
  args=$(echo "$name" | sed -E 's/^val[0-9]+\.//; s/_gcc\.txt$//; s/_/ /g')
  ./sim $args traces/gcc_trace.txt > "test_out/$name"
  if diff -iw <(sed 's/traces\///' "test_out/$name") "$ref" > /dev/null; then echo "PASS  $name"; pass=$((pass+1));
  else echo "FAIL  $name"; fail=$((fail+1)); fi
done
echo "$pass passed, $fail failed"; [ $fail -eq 0 ]
