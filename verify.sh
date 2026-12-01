#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ $EUID -eq 0 ]]; then echo 'Run from your graphical login as your normal user.' >&2; exit 1; fi
scratch=$(mktemp -d)
label="org.rogeryeoh.trackpad-speaker.test.$UID.$$"
domain="gui/$UID"
readerPID=
bootstrapped=0
cleanup() {
    if [[ -n $readerPID ]]; then kill "$readerPID" 2>/dev/null || true; wait "$readerPID" 2>/dev/null || true; fi
    if (( bootstrapped )); then launchctl bootout "$domain/$label" 2>/dev/null || true; fi
    rm -rf "$scratch"
}
trap cleanup EXIT
BUILD_DIR="$scratch" TRACKPAD_TEST_BUILD=1 ./build.sh
testBinary="$scratch/trackpad-speaker-test"
plutil -create xml1 "$scratch/relay.plist"
plutil -insert Label -string "$label" "$scratch/relay.plist"
plutil -insert ProgramArguments -xml '<array/>' "$scratch/relay.plist"
plutil -insert ProgramArguments.0 -string "$testBinary" "$scratch/relay.plist"
plutil -insert ProgramArguments.1 -string --test-relay "$scratch/relay.plist"
plutil -insert ProgramArguments.2 -string "$label" "$scratch/relay.plist"
plutil -insert MachServices -xml '<dict/>' "$scratch/relay.plist"
# The Mach service key contains periods, so set the dictionary as an XML value.
plutil -replace MachServices -xml "<dict><key>$label</key><true/></dict>" "$scratch/relay.plist"
launchctl bootstrap "$domain" "$scratch/relay.plist"
bootstrapped=1
"$testBinary" --test-receive "$label" >"$scratch/reader.log" 2>&1 &
readerPID=$!
for (( attempt=0; attempt<30; ++attempt )); do
    if grep -q 'relay=connected' "$scratch/reader.log"; then break; fi
    sleep 0.1
done
"$testBinary" --test-send "$label"
sleep 1.2
launchctl bootout "$domain/$label"
bootstrapped=0
sleep 1.2
cat "$scratch/reader.log"
awk '
  /route=trackpad relay=connected/ && /nonzero=[1-9][0-9]*/ { ++audio }
  /route=trackpad relay=connected/ && /drops=[1-9][0-9]*/ { lost = 1 }
  /route=trackpad relay=connected frames=0 nonzero=0/ && audio { drained = 1 }
  /relay=unavailable/ && drained { disconnected = 1 }
  END { exit !(audio >= 2 && lost && drained && disconnected) }
' "$scratch/reader.log"
echo 'Local XPC check passed: nonzero PCM, overflow, drain and disconnected relay.'
