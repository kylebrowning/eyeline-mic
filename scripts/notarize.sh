#!/bin/zsh
# Notarizes the installer packages and staples the tickets to them.
#
# Usage:
#   scripts/notarize.sh <keychain profile> [package ...]
#
# If you give no package, the script uses build/EyelineMic.pkg and build/EyelineMicUninstaller.pkg.
# Run scripts/build-pkg.sh first. The packages must have a Developer ID Installer signature,
# and the plug-in must have a Developer ID Application signature.
#
# The keychain profile holds the credentials for the notary service. Make it one time:
#   xcrun notarytool store-credentials <keychain profile> \
#       --apple-id <Apple Account email> --team-id ABBM6U9RM5
# The command asks for an app-specific password. Make one at https://account.apple.com.
# The password stays in your keychain. This script reads only the profile name.

set -euo pipefail

root="${0:A:h:h}"

if [[ $# -lt 1 || "$1" == "-h" || "$1" == "--help" ]]; then
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
    [[ $# -ge 1 ]] && exit 0 || exit 1
fi

profile="$1"
shift
packages=("$@")
if [[ ${#packages[@]} -eq 0 ]]; then
    packages=("$root/build/EyelineMic.pkg" "$root/build/EyelineMicUninstaller.pkg")
fi

for package in "${packages[@]}"; do
    if [[ ! -f "$package" ]]; then
        echo "Error: $package does not exist. Run scripts/build-pkg.sh first." >&2
        exit 1
    fi
    if ! pkgutil --check-signature "$package" | grep -q "Developer ID Installer"; then
        echo "Error: $package has no Developer ID Installer signature. The notary service rejects it." >&2
        exit 1
    fi
done

for package in "${packages[@]}"; do
    echo "Submit $package to the notary service. This can take some minutes."
    xcrun notarytool submit "$package" --keychain-profile "$profile" --wait
    xcrun stapler staple "$package"
    xcrun stapler validate "$package"
    spctl --assess --type install --verbose=2 "$package"
done

echo "The packages are notarized and stapled."
