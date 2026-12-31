#!/bin/sh
# Temporary BananaOS Ports entry. A request is consumed once, never in the release directory.
set -eu
cd /data/roms/ports/gothic2/qa/native45
[ -s request ] && [ ! -e running ] || exit 2
mv request running
read -r run slot <running
case "$run" in ''|*[!a-zA-Z0-9_-]*) exit 2 ;; esac
case "$slot" in 1|3|4) ;; *) exit 2 ;; esac
[ -d "$run" ] && [ ! -e "$run/status" ] || exit 2
echo started >"$run/status"
finish() {
  rc=$?
  trap - EXIT
  mv running "$run/request"
  echo "$rc" >"$run/status"
}
trap finish EXIT
while IFS='=' read -r key value; do
  case "$key" in
    RGDS_QA_*|RGDS_UNCAPPED|RGDS_SECONDS|RGDS_HEADLESS) export "$key=$value" ;;
    *) exit 2 ;;
  esac
done <"$run/options"
export RGDS_QA_DIR="$run" RGDS_PROFILE=trace.dat RGDS_PIPELINE_CACHE="$PWD/cache.vk"
cp "save_slot_$slot.sav" "$run/"
sha256sum Gothic2Notr-qa Gothic2.sh "save_slot_$slot.sav" >"$run/inputs.sha256"
sh ./Gothic2.sh --qa45 -save "$slot"
