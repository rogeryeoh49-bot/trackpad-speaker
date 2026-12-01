#!/bin/bash
set -euo pipefail
if [[ $EUID -ne 0 ]]; then
    echo 'Quit the helper and switch to the built-in speakers first, then run sudo ./uninstall.sh.'
    exit 1
fi
if [[ ${SUDO_UID:-0} != 0 ]]; then
    helper="gui/$SUDO_UID/org.rogeryeoh.trackpad-speaker.helper"
    if launchctl print "$helper" >/dev/null 2>&1; then launchctl bootout "$helper"; fi
    launchctl disable "$helper" 2>/dev/null || true
fi
label=org.rogeryeoh.trackpad-speaker.relay
daemon="/Library/LaunchDaemons/$label.plist"
support="/Library/Application Support/Trackpad Speaker"
if launchctl print "system/$label" >/dev/null 2>&1; then
    launchctl bootout "system/$label"
fi
rm -f "$daemon" "$support/trackpad-speaker" "$support/NoSpeaker-MIT.txt"
if [[ -d $support ]]; then rmdir "$support"; fi
rm -rf "/Library/Audio/Plug-Ins/HAL/Trackpad Speaker.driver"
echo 'Removed. Reboot macOS to unload any remaining driver instance.'
