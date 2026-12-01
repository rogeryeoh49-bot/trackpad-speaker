#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ $EUID -eq 0 ]]; then echo 'Run the helper as the logged-in user.' >&2; exit 1; fi
domain="gui/$UID"
label=org.rogeryeoh.trackpad-speaker.helper
job="$domain/$label"
agents="$HOME/Library/LaunchAgents"
plist="$agents/$label.plist"
installed="/Library/Application Support/Trackpad Speaker/trackpad-speaker"
case ${1:-status} in
    start)
        if [[ ! -x $installed ]]; then
            echo 'Install the HAL driver and helper first.' >&2
            exit 1
        fi
        mkdir -p "$agents"
        if ! cmp -s src/HelperAgent.plist "$plist"; then
            plutil -lint src/HelperAgent.plist
            if launchctl print "$job" >/dev/null 2>&1; then launchctl bootout "$job"; fi
            /usr/bin/install -m 0644 src/HelperAgent.plist "$plist"
        fi
        launchctl enable "$job"
        if ! launchctl print "$job" >/dev/null 2>&1; then
            launchctl bootstrap "$domain" "$plist"
        fi
        echo 'Helper enabled at login. Choose Trackpad Speaker in Sound output.'
        ;;
    stop)
        if launchctl print "$job" >/dev/null 2>&1; then launchctl bootout "$job"; fi
        if [[ -f $plist ]]; then /bin/unlink "$plist"; fi
        echo 'Helper stopped. Login startup disabled.'
        ;;
    bass-on|bass-off)
        setting="${1#bass-}"
        shift
        "$installed" --bass "$setting" "$@"
        if launchctl print "$job" >/dev/null 2>&1; then launchctl bootout "$job"; fi
        exec "$PWD/helper.sh" start
        ;;
    status) launchctl print "$job" ;;
    *) echo 'Usage: ./helper.sh start|stop|status|bass-on|bass-off [HZ]' >&2; exit 64 ;;
esac
