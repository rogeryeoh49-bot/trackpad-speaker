#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ $EUID -ne 0 ]]; then
    echo 'Install writes to /Library/Audio/Plug-Ins/HAL, /Library/LaunchDaemons and /Library/Application Support.'
    echo 'Run sudo ./install.sh from this folder to authorize installation.'
    exit 1
fi

hal=/Library/Audio/Plug-Ins/HAL
driver="$hal/Trackpad Speaker.driver"
support="/Library/Application Support/Trackpad Speaker"
label=org.rogeryeoh.trackpad-speaker.relay
daemon="/Library/LaunchDaemons/$label.plist"
build=${BUILD_DIR:-"$PWD/build"}
sourceDriver="$build/Trackpad Speaker.driver"
sourceHelper="$build/trackpad-speaker"
if [[ ${1:-} == --refresh-helper ]]; then
    if [[ ! -d $driver || ! -d $support || -L $support || ! -f $daemon ]]; then
        echo 'A full installation is required before updating the helper.' >&2
        exit 1
    fi
    codesign --verify --strict "$sourceHelper"
    stagedHelper=$(mktemp "$support/.trackpad-speaker.XXXXXX")
    trap '/bin/unlink "$stagedHelper" 2>/dev/null || true' EXIT
    /usr/bin/install -o root -g wheel -m 0755 "$sourceHelper" "$stagedHelper"
    codesign --verify --strict "$stagedHelper"
    /usr/bin/install -o root -g wheel -m 0644 licenses/NoSpeaker-MIT.txt "$support/NoSpeaker-MIT.txt"
    mv -f "$stagedHelper" "$support/trackpad-speaker"
    echo 'Helper updated. Restart your user helper to use the new build.'
    exit 0
fi
if [[ $# -ne 0 ]]; then echo 'Usage: sudo ./install.sh [--refresh-helper]' >&2; exit 64; fi
for path in "$driver" "$support" "$daemon"; do
    if [[ -e $path || -L $path ]]; then
        echo "Already installed or present: $path. Run uninstall.sh before reinstalling." >&2
        exit 1
    fi
done
codesign --verify --strict "$sourceDriver"
codesign --verify --strict "$sourceHelper"
plutil -lint src/Relay.plist
umask 022
mkdir -p "$hal"
stage=$(mktemp -d "$hal/.trackpad-speaker.XXXXXX")
installedDriver=0
installedSupport=0
installedDaemon=0
bootstrapped=0
rollback() {
    local status=$?
    if (( status != 0 )); then
        if (( bootstrapped )); then launchctl bootout "system/$label" || true; fi
        if (( installedDaemon )); then rm -f "$daemon"; fi
        if (( installedSupport )); then rm -f "$support/trackpad-speaker" "$support/NoSpeaker-MIT.txt"; rmdir "$support"; fi
        if (( installedDriver )); then rm -rf "$driver"; fi
    fi
    rm -rf "$stage"
}
trap rollback EXIT

ditto --noqtn "$sourceDriver" "$stage/Trackpad Speaker.driver"
chown -R root:wheel "$stage/Trackpad Speaker.driver"
chmod -R go-w "$stage/Trackpad Speaker.driver"
codesign --verify --strict "$stage/Trackpad Speaker.driver"
/usr/bin/install -d -o root -g wheel -m 0755 "$support"
installedSupport=1
/usr/bin/install -o root -g wheel -m 0755 "$sourceHelper" "$support/trackpad-speaker"
/usr/bin/install -o root -g wheel -m 0644 licenses/NoSpeaker-MIT.txt "$support/NoSpeaker-MIT.txt"
/usr/bin/install -o root -g wheel -m 0644 src/Relay.plist "$daemon"
installedDaemon=1
launchctl bootstrap system "$daemon"
bootstrapped=1
mv "$stage/Trackpad Speaker.driver" "$driver"
installedDriver=1
echo 'Installed. Reboot macOS to load the driver. Choose the output manually after you log back in.'
