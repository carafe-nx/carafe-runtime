#!/bin/sh
set -eu

scripts_directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
case $(uname -s) in
    MINGW*|MSYS*|CYGWIN*)
        if command -v py >/dev/null 2>&1; then
            exec py -3 "$scripts_directory/build-docker.py" "$@"
        fi
        ;;
esac
if command -v python3 >/dev/null 2>&1; then
    exec python3 "$scripts_directory/build-docker.py" "$@"
fi
exec python "$scripts_directory/build-docker.py" "$@"
