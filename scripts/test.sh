#!/bin/zsh
# Tests the Eyeline Mic plug-in without Core Audio.
#
# Usage:
#   scripts/test.sh
#
# The script compiles the plug-in source with a test harness and runs the harness.
# The harness uses the address sanitizer and the undefined behavior sanitizer.
# The script does not install the plug-in and does not need an administrator password.
# The output goes to build/Tests.

set -euo pipefail

root="${0:A:h:h}"
output_dir="$root/build/Tests"
mkdir -p "$output_dir"

clang -std=gnu17 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -framework CoreAudio -framework CoreFoundation \
    -o "$output_dir/PlugInHarness" \
    "$root/Sources/EyelineAudio.c" \
    "$root/Tests/PlugInHarness.c"

"$output_dir/PlugInHarness"
