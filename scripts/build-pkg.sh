#!/bin/zsh
# Builds a release of Eyeline Mic and makes the installer packages.
#
# Usage:
#   scripts/build-pkg.sh
#
# The script makes two packages in build/:
#   EyelineMic.pkg             installs the plug-in in /Library/Audio/Plug-Ins/HAL and restarts coreaudiod.
#   EyelineMicUninstaller.pkg  removes the plug-in and restarts coreaudiod.
#
# Signing:
#   If the keychain has a "Developer ID Application" identity for team ABBM6U9RM5, the script signs
#   the plug-in with it. Otherwise it signs the plug-in with "Apple Development". Use that build
#   only for tests on your own Mac.
#   If the keychain has a "Developer ID Installer" identity for the team, the script signs the packages
#   with it. Otherwise the packages are not signed.
#   Only a Developer ID build can be notarized. Run scripts/notarize.sh after this script.
#
# The script does not install anything.

set -euo pipefail

# Do not put AppleDouble files ("._" files) for extended attributes in the payload.
export COPYFILE_DISABLE=1

team="ABBM6U9RM5"
root="${0:A:h:h}"
build_dir="$root/build"
derived_data="$build_dir/DerivedData"
pkg_dir="$build_dir/pkg"
product="$derived_data/Build/Products/Release/EyelineAudio.driver"
identifier="com.grasscove.eyeline.mac.audio.pkg"
uninstall_identifier="com.grasscove.eyeline.mac.audio.uninstall"

case "${1:-}" in
    -h|--help)
        sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
esac

# Prints the SHA-1 hash of the first valid identity whose name starts with $1 and that belongs to the team.
find_identity() {
    local kind="$1" policy="$2"
    security find-identity -v ${=policy} 2>/dev/null \
        | grep "\"$kind: .*($team)\"" \
        | head -n 1 \
        | awk '{ print $2 }' || true
}

application_identity="$(find_identity "Developer ID Application" "-p codesigning")"
installer_identity="$(find_identity "Developer ID Installer" "-p basic")"

# 1. Build the plug-in for Apple silicon and Intel.
build_settings=()
if [[ -n "$application_identity" ]]; then
    echo "Sign the plug-in with Developer ID Application ($application_identity)."
    build_settings=(
        CODE_SIGN_STYLE=Manual
        CODE_SIGN_IDENTITY="$application_identity"
        DEVELOPMENT_TEAM="$team"
        OTHER_CODE_SIGN_FLAGS=--timestamp
    )
else
    echo "WARNING: No Developer ID Application identity for team $team."
    echo "         The plug-in gets an Apple Development signature. Use this build only on your own Mac."
fi

rm -rf "$product" "$pkg_dir"
xcodebuild \
    -project "$root/EyelineMic.xcodeproj" \
    -scheme EyelineMic \
    -configuration Release \
    -destination 'generic/platform=macOS' \
    -derivedDataPath "$derived_data" \
    -quiet \
    build "${build_settings[@]}"

# 2. Check the build.
codesign --verify --strict --deep --verbose=1 "$product"
if ! nm -gU "$product/Contents/MacOS/EyelineAudio" | grep -q " _EyelineAudio_Create$"; then
    echo "Error: the plug-in does not export EyelineAudio_Create." >&2
    exit 1
fi
echo "Architectures: $(lipo -archs "$product/Contents/MacOS/EyelineAudio")"
version="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$product/Contents/Info.plist")"
echo "Version: $version"

# 3. Make the component package. The payload goes to /Library/Audio/Plug-Ins/HAL.
mkdir -p "$pkg_dir/root" "$pkg_dir/uninstall-scripts"
ditto --noextattr --noqtn "$product" "$pkg_dir/root/EyelineAudio.driver"

# The installer must always write to /Library/Audio/Plug-Ins/HAL.
# A relocatable bundle can go to the place of an other copy with the same bundle ID, for example a build folder.
pkgbuild --analyze --root "$pkg_dir/root" "$pkg_dir/component.plist" >/dev/null
plutil -replace 0.BundleIsRelocatable -bool NO "$pkg_dir/component.plist"
plutil -replace 0.BundleIsVersionChecked -bool NO "$pkg_dir/component.plist"

pkgbuild \
    --root "$pkg_dir/root" \
    --component-plist "$pkg_dir/component.plist" \
    --identifier "$identifier" \
    --version "$version" \
    --install-location "/Library/Audio/Plug-Ins/HAL" \
    --scripts "$root/Installer/scripts" \
    --quiet \
    "$pkg_dir/EyelineMic-component.pkg"

# 4. Make the uninstaller component package. It has no payload. Its postinstall script is scripts/uninstall.sh.
cp "$root/scripts/uninstall.sh" "$pkg_dir/uninstall-scripts/postinstall"
chmod +x "$pkg_dir/uninstall-scripts/postinstall"
pkgbuild \
    --nopayload \
    --identifier "$uninstall_identifier" \
    --version "$version" \
    --scripts "$pkg_dir/uninstall-scripts" \
    --quiet \
    "$pkg_dir/EyelineMicUninstaller-component.pkg"

# 5. Make the product packages that the user opens.
# Writes a distribution file. $1 is the title, $2 is the package identifier, $3 is the component file.
write_distribution() {
    cat <<XML
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>$1</title>
    <options customize="never" require-scripts="false" hostArchitectures="arm64,x86_64"/>
    <domains enable_anywhere="false" enable_currentUserHome="false" enable_localSystem="true"/>
    <allowed-os-versions>
        <os-version min="14.0"/>
    </allowed-os-versions>
    <choices-outline>
        <line choice="default">
            <line choice="$2"/>
        </line>
    </choices-outline>
    <choice id="default"/>
    <choice id="$2" visible="false">
        <pkg-ref id="$2"/>
    </choice>
    <pkg-ref id="$2" version="$version" onConclusion="none">$3</pkg-ref>
</installer-gui-script>
XML
}

write_distribution "Eyeline Mic" "$identifier" "EyelineMic-component.pkg" > "$pkg_dir/EyelineMic.dist"
write_distribution "Uninstall Eyeline Mic" "$uninstall_identifier" "EyelineMicUninstaller-component.pkg" > "$pkg_dir/EyelineMicUninstaller.dist"

sign_arguments=()
if [[ -n "$installer_identity" ]]; then
    echo "Sign the packages with Developer ID Installer ($installer_identity)."
    sign_arguments=(--sign "$installer_identity" --timestamp)
else
    echo "WARNING: No Developer ID Installer identity for team $team. The packages are not signed."
fi

for name in EyelineMic EyelineMicUninstaller; do
    rm -f "$build_dir/$name.pkg"
    productbuild \
        --distribution "$pkg_dir/$name.dist" \
        --package-path "$pkg_dir" \
        "${sign_arguments[@]}" \
        --quiet \
        "$build_dir/$name.pkg"
done

echo
echo "Packages:"
echo "  $build_dir/EyelineMic.pkg"
echo "  $build_dir/EyelineMicUninstaller.pkg"
if [[ -n "$application_identity" && -n "$installer_identity" ]]; then
    echo "Next step: scripts/notarize.sh <keychain profile>"
else
    echo "These packages cannot be notarized. They need Developer ID identities."
fi
