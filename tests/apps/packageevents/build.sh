#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
args=() app_classes=
while [[ $# -gt 0 ]]; do
  case $1 in
    --app-classes) app_classes=$2; shift 2 ;;
    *) args+=("$1"); shift ;;
  esac
done
[[ -n $app_classes && -f $app_classes ]] || { echo 'Package event control requires --app-classes' >&2; exit 2; }
bash "$here/build-targets.sh" "${args[@]}"
bash "$here/build-observer.sh" "${args[@]}" --app-classes "$app_classes"
