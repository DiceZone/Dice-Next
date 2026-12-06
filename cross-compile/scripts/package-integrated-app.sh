#!/usr/bin/env bash
set -euo pipefail

manifest=app-release-manifest.json
client=$(jq -er --arg os "$APP_OS" --arg arch "$APP_ARCH" '
  .assets[] | select(.os == $os and .arch == $arch) | .name' "$manifest")
digest=$(jq -er --arg name "$client" '.assets[] | select(.name == $name) | .sha256' "$manifest")
[[ "$client" =~ ^[A-Za-z0-9][A-Za-z0-9._-]+$ && "$digest" =~ ^[a-f0-9]{64}$ ]]

inputs=(core-input/*)
[[ ${#inputs[@]} -eq 1 && -f "${inputs[0]}" ]]
core_archive=${inputs[0]}
work=$(mktemp -d "${RUNNER_TEMP:?}/dice-app-bundle.XXXXXX")
stage="$work/DiceNext-App"
mkdir -p "$stage/client" app-dist
gh release download "$APP_TAG" --repo DiceZone/Dice-Next-App --pattern "$client" --output "$work/$client"
printf '%s  %s\n' "$digest" "$work/$client" | shasum -a 256 -c -

name="DiceNext-App-with-core-$RELEASE_STEM-$APP_OS-$APP_ARCH"
case "$APP_OS" in
  windows)
    unzip -q "$core_archive" -d "$work/extracted"
    core_roots=("$work"/extracted/*)
    [[ ${#core_roots[@]} -eq 1 && -f "${core_roots[0]}/dice-next.exe" && -f "${core_roots[0]}/app/dice-next-core.exe" ]]
    mv -- "${core_roots[0]}" "$stage/core"
    mv -- "$work/$client" "$stage/DiceNext-App.exe"
    rmdir "$stage/client"
    output="$PWD/app-dist/$name.zip"
    (cd "$work" && zip -qr "$output" DiceNext-App)
    ;;
  linux|macos)
    mkdir "$stage/core"
    tar -xzf "$core_archive" --strip-components 1 -C "$stage/core"
    test -x "$stage/core/dice-next-server"
    shasum -a 256 "$core_archive" | cut -d ' ' -f 1 > "$stage/core/.bundle-version"
    if [[ "$APP_OS" == macos ]]; then
      mount="$work/client-volume"
      mkdir "$mount"
      hdiutil attach "$work/$client" -readonly -nobrowse -mountpoint "$mount"
      trap 'hdiutil detach "$mount" || true' EXIT
      ditto "$mount/Dice!Next.app" "$stage/client/Dice!Next.app"
      hdiutil detach "$mount"
      trap - EXIT
      test -x "$stage/client/Dice!Next.app/Contents/MacOS/Dice!Next"
      install -m 0755 cross-compile/scripts/launch-integrated-app.sh "$stage/Launch Dice!Next App.command"
      hdiutil create -volname 'Dice!Next App with core' -srcfolder "$stage" -format UDZO "$PWD/app-dist/$name.dmg"
    else
      install -m 0755 "$work/$client" "$stage/client/DiceNext.AppImage"
      install -m 0755 cross-compile/scripts/launch-integrated-app.sh "$stage/Launch DiceNext App.sh"
      tar -C "$work" -czf "$PWD/app-dist/$name.tar.gz" DiceNext-App
    fi
    ;;
esac
