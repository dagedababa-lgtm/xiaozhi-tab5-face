#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -z "${IDF_PATH:-}" ] && [ -f "$HOME/esp-idf/export.sh" ]; then
    export PATH="$HOME/.workbuddy/binaries/python/versions/3.13.12/bin:$HOME/.espressif/python_env/idf6.1_py3.13_env/bin:$PATH"
    source "$HOME/esp-idf/export.sh" >/dev/null 2>&1
fi

cd "$SCRIPT_DIR"
if [ $# -ge 1 ]; then
    idf.py -p "$1" flash
else
    idf.py flash
fi
