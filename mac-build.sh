#!/bin/bash
# Build + smoke-test Audinaut on macOS.
# Run it like this:
#     bash mac-build.sh
#
# Prerequisites: Xcode Command Line Tools, CMake and Git on the PATH
# (e.g. `brew install cmake git`). The first configure downloads
# JUCE 8.0.8 from GitHub - allow a few minutes.
set -euo pipefail

cd "$(dirname "$0")"

for tool in git cmake; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "$tool was not found on the PATH. Install it, open a fresh terminal, then run this script again." >&2
        exit 1
    fi
done

echo '=== Configuring (first run downloads JUCE - allow a few minutes) ==='
cmake -B build -G 'Unix Makefiles' -DCMAKE_BUILD_TYPE=Release

echo '=== Building (Release) ==='
cmake --build build --parallel

APP='build/Audinaut_artefacts/Release/Audinaut.app'
if [ ! -e "$APP" ]; then
    echo "Missing expected artefact: $APP" >&2
    exit 1
fi
du -sh "$APP"

echo '=== Smoke test ==='
# --smoke-test builds the UI, enumerates devices and quits with 0/1.
open -W "$APP" --args --smoke-test
echo 'Smoke test passed.'
echo "App: $APP"
