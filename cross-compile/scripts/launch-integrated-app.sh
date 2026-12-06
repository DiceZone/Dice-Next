#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")" && pwd)
core="$root/core"
if [[ $(uname -s) == Darwin ]]; then
  client="$root/client/Dice!Next.app/Contents/MacOS/Dice!Next"
  state="$HOME/Library/Application Support/DiceNext/Core"
else
  client="$root/client/DiceNext.AppImage"
  state="${XDG_DATA_HOME:-$HOME/.local/share}/dicenext/core"
  export APPIMAGE_EXTRACT_AND_RUN=${APPIMAGE_EXTRACT_AND_RUN:-1}
fi

mkdir -p "$state"
lock="$state/.app-instance"
if ! mkdir "$lock" 2>/dev/null; then
  owner=$(cat "$lock/pid" 2>/dev/null || true)
  if [[ "$owner" =~ ^[0-9]+$ ]] && ! kill -0 "$owner" 2>/dev/null; then
    rm -f -- "$lock/pid"
    rmdir -- "$lock"
    mkdir "$lock"
  else
    printf '%s\n' 'Dice!Next App is already running.' >&2
    exit 1
  fi
fi
printf '%s\n' "$$" > "$lock/pid"

core_pid=''
cleanup() {
  if [[ -n "$core_pid" ]]; then
    kill -TERM "$core_pid" 2>/dev/null || true
    for ((attempt=0; attempt<50; attempt++)); do
      kill -0 "$core_pid" 2>/dev/null || break
      sleep 0.1
    done
    kill -KILL "$core_pid" 2>/dev/null || true
    wait "$core_pid" 2>/dev/null || true
  fi
  rm -f -- "$lock/pid"
  rmdir -- "$lock"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# The core resolves its data and resources from its working directory. Keep
# that directory stable across downloads and refresh only shipped resources.
if [[ ! -d "$state/data" ]]; then
  cp -a -- "$core/data" "$state/"
fi
version=$(cat "$core/.bundle-version")
if [[ $(cat "$state/.bundle-version" 2>/dev/null || true) != "$version" || ! -f "$state/web/dist/index.html" ]]; then
  for resource in web i18n decks card-templates docs lib cacert.pem update-mirrors.json; do
    if [[ -e "$core/$resource" ]]; then
      cp -a -- "$core/$resource" "$state/"
    fi
  done
  printf '%s\n' "$version" > "$state/.bundle-version"
fi

rm -f -- "$state/.panel-url"
(
  cd -- "$state"
  export DICENEXT_APP_MANAGED=1
  if [[ $(uname -s) == Linux ]]; then
    export LD_LIBRARY_PATH="$core/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  fi
  exec "$core/dice-next-server"
) &
core_pid=$!

for ((attempt=0; attempt<200; attempt++)); do
  kill -0 "$core_pid" 2>/dev/null || break
  if [[ -s "$state/.panel-url" ]]; then
    url=$(cat "$state/.panel-url")
    if [[ "$url" =~ ^http://127\.0\.0\.1:[0-9]+/$ ]]; then
      DICENEXT_BUNDLED_CORE_URL="$url" "$client" "$@"
      exit
    fi
  fi
  sleep 0.1
done

printf '%s\n' 'The bundled Dice!Next core did not start.' >&2
exit 1
