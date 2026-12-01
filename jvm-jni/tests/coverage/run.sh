#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
python3 jvm-jni/tests/coverage/jni_symbols.py
exec python3 jvm-jni/tests/run.py --group coverage "$@"
