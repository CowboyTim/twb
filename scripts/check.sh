#!/bin/sh
# Builds and tests the given presets, by default all that CI runs.
set -eu
cd "$(dirname "$0")/.."

[ $# -gt 0 ] || set -- debug release clang asan fuzz
logs=$(mktemp -d)
trap 'rm -rf "$logs"' EXIT
jobs=$(($(nproc) / $# + 1))

# run STEP: runs step_STEP for every preset at the same time, then prints the
# output of each. Fails if any of them did.
run() {
  pids=
  for preset in $presets; do
    "step_$1" "$preset" >"$logs/$preset" 2>&1 &
    pids="$pids $!"
  done
  status=0
  for pid in $pids; do
    wait "$pid" || status=1
  done
  for preset in $presets; do
    echo "== $1 $preset"
    cat "$logs/$preset"
  done
  return $status
}

step_build() {
  cmake --preset "$1" && cmake --build --preset "$1" -j "$jobs"
}

step_test() {
  ctest --preset "$1"
}

presets="$*"
run build
run test
