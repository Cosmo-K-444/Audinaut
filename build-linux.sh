#!/bin/bash
# Build + smoke-test Audinaut on Linux (verification build).
# Windows/macOS are the real targets; this just proves the code
# compiles and the app starts. Run from the repo root:
#     bash build-linux.sh
set -euo pipefail

cd "$(dirname "$0")"

for tool in git cmake; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "$tool was not found on the PATH." >&2
        exit 1
    fi
done

# Reuse Choodle's already-fetched JUCE 8.0.8 if it is there, so the
# first configure does not need to download it again.
JUCE_SRC="$HOME/workspace/choodle/build/_deps/juce-src"
EXTRA_ARGS=()
if [ -d "$JUCE_SRC/modules/juce_gui_basics" ]; then
    echo "Reusing JUCE from $JUCE_SRC"
    EXTRA_ARGS=(-DFETCHCONTENT_SOURCE_DIR_JUCE="$JUCE_SRC")
else
    echo "No local JUCE copy found - configure will download JUCE 8.0.8."
fi

echo '=== Configuring ==='
cmake -B build -DCMAKE_BUILD_TYPE=Release "${EXTRA_ARGS[@]}"

echo '=== Building ==='
# --parallel 2, not all cores: a clean build of JUCE with unlimited
# jobs OOMs this VM (6 GB RAM; cc1plus killed on 4 Dec 2026).
# Two jobs is slower but fits. Windows/macOS scripts are unaffected.
cmake --build build --parallel 2

echo '=== Smoke test (headless, under Xvfb) ==='
xvfb-run -a "build/Audinaut_artefacts/Release/Audinaut" --smoke-test
echo 'Smoke test passed.'
echo 'App: build/Audinaut_artefacts/Release/Audinaut'
