#!/bin/sh
set -eu

cd "$(dirname "$0")"
exec swift build --manifest-cache none "$@"
