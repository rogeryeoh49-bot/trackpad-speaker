#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ $EUID -eq 0 ]]; then echo 'Run the sweep in your regular macOS login.' >&2; exit 1; fi
job="gui/$UID/org.rogeryeoh.trackpad-speaker.helper"
resume=0
cleanup() {
    if (( resume )); then ./helper.sh start; fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if launchctl print "$job" >/dev/null 2>&1; then
    launchctl bootout "$job"
    resume=1
fi
case ${1:-} in
    '') ./build/trackpad-speaker --sweep ;;
    --low) ./build/trackpad-speaker --sweep-low ;;
    *) echo 'Usage: Trackpad Sweep.command [--low]' >&2; exit 64 ;;
esac
