#!/bin/sh
# Builds the pinned libraries and installs the test server's Python packages,
# all under .deps/. Safe to run again; only changed parts are rebuilt.
set -eu
cd "$(dirname "$0")/.."

cmake -S third_party -B .deps/build -G Ninja
cmake --build .deps/build -j 3

[ -x .deps/venv/bin/python ] || python3 -m venv .deps/venv
.deps/venv/bin/pip install --quiet --require-hashes -r tests/requirements.txt
