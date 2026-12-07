#!/usr/bin/env bash
# Turn the published Dice!Next.app into a single App that starts its own core.
#
#   embed-core-macos.sh <Dice!Next.app> <extracted macOS core release> <amd64|arm64>
#
# The core release goes to Contents/Resources/core unchanged and the launcher
# from cross-compile/macos/app-launcher.c becomes the bundle's main executable.
# The result is signed ad hoc as one bundle, so macOS asks to allow the App
# once instead of asking again for every executable it starts.
set -euo pipefail

app=$1
core=$2
case "$3" in
  amd64) arch=x86_64 ;;
  arm64) arch=arm64 ;;
  *) echo "Unknown macOS architecture: $3" >&2; exit 1 ;;
esac
here=$(cd -- "$(dirname -- "$0")" && pwd)
contents="$app/Contents"
client="$contents/MacOS/Dice!Next"
launcher="$contents/MacOS/DiceNext-Launcher"

test -x "$client"
test -x "$core/dice-next-server"
test -s "$core/.bundle-version"
bundle_id=$(plutil -extract CFBundleIdentifier raw "$contents/Info.plist")
minimum=$(plutil -extract LSMinimumSystemVersion raw "$contents/Info.plist")

mkdir -p "$contents/Resources"
ditto "$core" "$contents/Resources/core"
clang -O2 -Wall -Wextra -Werror -arch "$arch" -mmacosx-version-min="$minimum" \
  -o "$launcher" "$here/../macos/app-launcher.c"
plutil -replace CFBundleExecutable -string DiceNext-Launcher "$contents/Info.plist"

# Nested code first, the bundle last; the bundle signature seals all of it.
while IFS= read -r -d '' file; do
  if file -b "$file" | grep -q '^Mach-O'; then
    codesign --force --sign - "$file"
  fi
done < <(find "$contents/Resources/core" -type f -perm -u+x -print0)
# The client loses its App Sandbox entitlement here. Sandbox start-up needs the
# bundle identifier from the Info.plist bound to the main executable's
# signature, and the client is no longer the main executable; macOS kills it
# at launch otherwise. The core it talks to must run unsandboxed anyway to
# listen on the network and keep its data in Application Support.
codesign --force --sign - --identifier "$bundle_id" "$client"
codesign --force --sign - "$app"
codesign --verify --deep --strict --verbose=2 "$app"
test "$(lipo -archs "$launcher")" = "$arch"
