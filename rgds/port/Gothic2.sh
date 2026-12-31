#!/bin/sh
set -eu
base=$(CDPATH= cd "$(dirname "$0")" && pwd)
if [ "${1:-}" = --qa45 ]; then
  base=/data/roms/ports
fi
cd "$base/gothic2"
engine="$PWD/Gothic2Notr"
case "${1:-}" in
  "") unset RGDS_HEADLESS RGDS_CAPTURE RGDS_SECONDS; mode=play ;;
  --qa45)
    mode=$1
    shift
    [ -n "${RGDS_QA_DIR:-}" ] || exit 2
    case "$RGDS_QA_DIR" in *[!a-zA-Z0-9_-]*) exit 2 ;; esac
    engine="$PWD/qa/native45/Gothic2Notr-qa"
    cd "qa/native45/$RGDS_QA_DIR"
    export RGDS_SECONDS="${RGDS_SECONDS:-240}" RGDS_REPLAY_GAME_CLOCK=1 ;;
  --test|--probe)
    mode=$1
    shift
    export RGDS_HEADLESS=1 RGDS_SECONDS="${RGDS_SECONDS:-35}"
    if [ -z "${RGDS_PROFILE:-}" ]; then
      export RGDS_CAPTURE="$PWD/qa/frame.rgba"
    fi
    mkdir -p qa
    cd qa ;;
  *) exit 2 ;;
esac
unset RGDS_ZH
if [ "${RGDS_LANG:-zh}" = zh ]; then
  for file in MENU.DAT GOTHIC.DAT OU.BIN font.bin theme.bin strings.bin; do
    if [ ! -s "$base/gothic2/zh/$file" ]; then
      unset RGDS_ZH
      break
    fi
    export RGDS_ZH="$base/gothic2/zh"
  done
fi
if [ -n "${RGDS_ZH:-}" ]; then
  if [ -z "${RGDS_HEADLESS:-}" ] && [ -z "${RGDS_TOUCH:-}" ]; then
    for node in /sys/class/input/event*; do
      case "$(readlink -f "$node/device")" in
        *fe5e0000.i2c*) export RGDS_TOUCH="/dev/input/${node##*/}"; break ;;
      esac
    done
  fi
fi
export RGDS_PIPELINE_CACHE="${RGDS_PIPELINE_CACHE:-$PWD/rgds.vkcache}"
mkdir -p logs
exec >>logs/start.log 2>&1
date -u
helper=/data/store/apps/peel3ds/runtime/vulkan.sh
game="$base/gothic2/game"
if [ "$mode" != --probe ]; then
for file in "$helper" "$engine" "$game/Data/Worlds_Addon.vdf" "$game/_work/Data/Scripts/_compiled/GOTHIC.DAT" "$game/system/Gothic.ini"; do
  [ -s "$file" ] || { echo "Missing $file"; exit 2; }
done
if [ ! -f Gothic.ini ]; then
  cat > Gothic.ini <<'EOF'
[INTERNAL]
vidResIndex=0
[ENGINE]
zCloudShadowScale=0
zEnvMappingEnabled=0
zWindEnabled=0
[RENDERER_D3D]
zFogRadial=0
[GAME]
enableMouse=1
useQuickSaveKeys=1
useGothic1Controls=0
subTitles=1
EOF
fi
fi
[ ! -e /run/peel-gpu ] || { echo "GPU busy"; exit 2; }
rt=$(sh "$helper" pick) || { echo "$rt"; exit 2; }
child=
finish() {
  trap - EXIT
  trap '' HUP INT TERM
  if [ -n "$child" ]; then
    kill -TERM "$child" 2>/dev/null || true
    wait "$child" || true
  fi
  if [ "$(cat /run/peel-gpu 2>/dev/null || true)" = "$$" ]; then
    sh "$helper" restore || exit 3
  fi
  [ -d /sys/module/panfrost ] && [ -c /dev/dri/renderD128 ] || exit 3
  echo "RESTORED panfrost"
}
trap finish EXIT
trap 'exit 143' HUP INT TERM
setsid sh "$helper" watch "$$" </dev/null >/dev/null 2>&1 &
sh "$helper" load "$rt" "$$"
export SDL_VIDEODRIVER=dummy SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=1
export ALSOFT_DRIVERS=alsa MALLOC_ARENA_MAX=2
export ALSOFT_CONF="$base/gothic2/alsoft.conf"
export VK_ICD_FILENAMES="$rt/lib/mali.json" VK_DRIVER_FILES="$rt/lib/mali.json"
export LD_LIBRARY_PATH="$rt/lib"
if [ "$mode" = --probe ]; then
  ./probe &
else
  "$engine" -g "$game" -g2 -aa 0 -ms 0 -rt 0 -gi 0 -bl 0 "$@" &
fi
child=$!
status=0
wait "$child" || status=$?
child=
echo "Gothic2Notr status=$status"
exit "$status"
