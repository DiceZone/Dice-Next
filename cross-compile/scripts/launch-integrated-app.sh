#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")" && pwd)
core="$root/core"
# Linux only. On macOS cross-compile/macos/app-launcher.c does this job from
# inside the App bundle.
client="$root/client/DiceNext.AppImage"
state="${XDG_DATA_HOME:-$HOME/.local/share}/dicenext/core"
# Working directories of the cores the user added in the App.
added="${state%/core}/cores"
export APPIMAGE_EXTRACT_AND_RUN=${APPIMAGE_EXTRACT_AND_RUN:-1}

mkdir -p "$state"
lock="$state/.app-instance"
if ! mkdir "$lock" 2>/dev/null; then
  owner=$(cat "$lock/pid" 2>/dev/null || true)
  if [[ "$owner" =~ ^[0-9]+$ ]] && ! kill -0 "$owner" 2>/dev/null; then
    rm -f -- "$lock/pid"
    rmdir -- "$lock"
    mkdir "$lock"
  else
    # Its window may be in the tray: have the running App show it.
    printf '%s\n' 'Dice!Next App is already running.' >&2
    DICENEXT_APP_SHOW=1 exec "$client"
  fi
fi
printf '%s\n' "$$" > "$lock/pid"

# After a crash or a reboot a recorded number may belong to another program.
is_core() {
  [[ "$1" =~ ^[0-9]+$ && "$(readlink "/proc/$1/exe" 2>/dev/null)" == */dice-next-server* ]]
}
# Stops all cores of this App side by side, whether this script or the App
# started them.
stop_cores() {
  local file pid alive attempt
  local -a pids=()
  # A core that has not replaced its subshell yet.
  for pid in $(jobs -pr); do pids+=("$pid"); done
  for file in "$state/.core.pid" "$added"/*/.core.pid; do
    pid=$(cat "$file" 2>/dev/null || true)
    if is_core "$pid"; then pids+=("$pid"); fi
  done
  if ((${#pids[@]} == 0)); then return 0; fi
  kill -TERM "${pids[@]}" 2>/dev/null || true
  for ((attempt=0; attempt<100; attempt++)); do
    alive=''
    for pid in "${pids[@]}"; do
      if is_core "$pid"; then alive=1; fi
    done
    if [[ -z "$alive" ]]; then return 0; fi
    sleep 0.1
  done
  for pid in "${pids[@]}"; do
    if is_core "$pid"; then kill -KILL "$pid" 2>/dev/null || true; fi
  done
}
cleanup() {
  stop_cores
  rm -f -- "$state/.core.pid" "$lock/pid"
  rmdir -- "$lock" 2>/dev/null || true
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

run_client() {
  DICENEXT_BUNDLED_CORE_STATE_DIR="$state" \
    DICENEXT_BUNDLED_CORE_BIN="$core/dice-next-server" \
    DICENEXT_BUNDLED_CORE_LIB="$core/lib" \
    DICENEXT_LAUNCHER_CORES=1 \
    "$client" "$@"
}

rm -f -- "$state/.panel-url" "$state/.core.pid"
unset DICENEXT_BUNDLED_CORE_URL
if [[ -e "$state/.app-no-autostart" ]]; then
  run_client "$@"
  exit
fi
(
  cd -- "$state"
  export DICENEXT_APP_MANAGED=1
  export LD_LIBRARY_PATH="$core/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  exec "$core/dice-next-server"
) &
core_pid=$!
printf '%s\n' "$core_pid" > "$state/.core.pid"

for ((attempt=0; attempt<200; attempt++)); do
  kill -0 "$core_pid" 2>/dev/null || break
  if [[ -s "$state/.panel-url" ]]; then
    url=$(cat "$state/.panel-url")
    if [[ "$url" =~ ^http://127\.0\.0\.1:[0-9]+/$ ]]; then
      export DICENEXT_BUNDLED_CORE_URL="$url"
      run_client "$@"
      exit
    fi
  fi
  sleep 0.1
done

printf '%s\n' 'The bundled Dice!Next core did not start.' >&2
exit 1
