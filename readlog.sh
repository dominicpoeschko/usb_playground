#!/usr/bin/env bash
# Show the current log of one main: from its running printer's history, else the end of the last log file.
#
#   BUILD_DIR=build_pico2 ./readlog.sh bulk        # last 60 lines of bulk_release_log's log
#   BUILD_DIR=build_pico  ./readlog.sh tty 200
set -u
REPO=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR=${BUILD_DIR:-$REPO/build_pico2}
shopt -s extglob
if [[ $# -ge 1 && $1 != +([0-9]) ]]; then
    T="$1_release_log"
    N=${2:-60}
else
    T=${T:?"usage: $0 <main> [lines], or T=<main>_<variant>"}
    N=${1:-60}
fi
# shellcheck source=kvasir-probe.sh
source "$REPO/kvasir-probe.sh"
probe_readlog "$T" "$N" && exit 0
echo "warning: no printer serves $T - showing the file as it was; ./devcycle.sh starts one" >&2
LOG=$(ls -t "$BUILD_DIR/rtt_log/$T"/*.rttlog 2>/dev/null | head -1)
[[ -n ${LOG:-} ]] || {
    echo "no rttlog in $BUILD_DIR/rtt_log/$T"
    exit 1
}
echo "== $LOG =="
tail -n "$N" "$LOG"
