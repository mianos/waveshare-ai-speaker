#!/usr/bin/env bash
# Stable build wrapper so the command string never changes (one approval covers
# all builds). Sets the esp32s3 target on first run, then builds.
set -e
set -o pipefail  # so a build failure isn't masked by the `tee | tail` pipeline
# No ESP-IDF on the Mac: builds run on esp-builder (~/walocal/AGENTS.md).
# Prefer the release/6.0 tree there; an explicit IDF_PATH overrides.
if [ -z "${IDF_PATH:-}" ]; then
    for c in /home/esp/esp-idf-6.0 "$HOME/esp-idf" "$HOME/.espressif/v6.0.3/esp-idf"; do
        if [ -f "$c/export.sh" ]; then IDF_PATH=$c; break; fi
    done
fi
if [ -z "${IDF_PATH:-}" ] || [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "build.sh: no ESP-IDF found; on the Mac run ~/walocal/esp.sh $(basename "$PWD")" >&2
    exit 1
fi
export IDF_PATH
. "$IDF_PATH/export.sh" >/dev/null 2>&1
cd "$(dirname "$0")"   # path-relative: survives a copy to the container
if [ ! -f sdkconfig ] || ! grep -q 'CONFIG_IDF_TARGET="esp32s3"' sdkconfig 2>/dev/null; then
    idf.py set-target esp32s3
fi
idf.py build 2>&1 | tee /tmp/ws_voice_build.log | tail -n 60
