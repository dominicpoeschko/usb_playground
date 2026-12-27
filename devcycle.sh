#!/usr/bin/env bash
# The inner loop for one main: build, flash (verified), and a headless log printer that stays on it.
#
#   BUILD_DIR=build_pico2 ./devcycle.sh bulk              # bulk_release_log
#   BUILD_DIR=build_pico  ./devcycle.sh tty debug         # any of debug / release / release_log / sanitize
#
# From the first option on, the words are those of kvasir_bench.py cycle: --jlink WHERE or --debug-probe WHERE for a
# probe other than the tree's, --no-build, --take-over; --dry-run says what it would do.
set -u
REPO=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR=$(cd "${BUILD_DIR:-$REPO/build_pico2}" && pwd) || exit 1
words=()
while [[ $# -gt 0 && $1 != --* ]]; do
    words+=("$1")
    shift
done
if [[ ${#words[@]} -ge 1 ]]; then
    T="${words[0]}_${words[1]:-release_log}"
else
    T=${T:?"usage: $0 <main> [variant] [option...], or T=<main>_<variant>"}
fi

# shellcheck source=kvasir-probe.sh
source "$REPO/kvasir-probe.sh"
probe_cycle "$T" "$@"
