#!/bin/sh
# Removes Eyeline Mic from this Mac.
#
# Usage:
#   scripts/uninstall.sh
#
# The script removes /Library/Audio/Plug-Ins/HAL/EyelineAudio.driver, removes the installer
# receipt, and restarts coreaudiod. If you do not run it as root, it asks for an administrator
# password through sudo.
#
# scripts/build-pkg.sh also puts this script in the uninstaller package as its postinstall script.
#
# CAUTION: Close calls and recordings before you run the script. The restart of coreaudiod stops
# all audio on the Mac for a few seconds.

set -eu

plugin="/Library/Audio/Plug-Ins/HAL/EyelineAudio.driver"
receipt="com.grasscove.eyeline.mac.audio.pkg"

case "${1:-}" in
    -h|--help)
        sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
esac

if [ "$(id -u)" -ne 0 ]; then
    exec sudo "$0" "$@"
fi

if [ -e "$plugin" ]; then
    echo "Remove $plugin."
    /bin/rm -rf "$plugin"
else
    echo "Eyeline Mic is not installed."
fi

/usr/sbin/pkgutil --forget "$receipt" >/dev/null 2>&1 || true

echo "Restart coreaudiod. Audio on the Mac stops for a few seconds."
/usr/bin/killall coreaudiod 2>/dev/null || true

echo "Eyeline Mic is removed."
exit 0
