#!/usr/bin/env bash
# Build a real installed app for microG cross-UID API isolation and runtime-permission tests.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# Metadata mutation tests use the ordinary unsigned fixture. The native caller
# producer requests SIGN_TEST_APK=1 explicitly for its separate verified APK.
APP_DIR=$here exec bash "$here/../lifecycle/build.sh" "$@"
