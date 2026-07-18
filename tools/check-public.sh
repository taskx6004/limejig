#!/usr/bin/env bash
set -euo pipefail

PROJECT_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
GUI_BUILD_DIR="${PROJECT_ROOT}/build/public-check-gui"
SKIP_GUI=0

if [[ ${1:-} == --skip-gui ]]; then
  SKIP_GUI=1
  shift
fi
[[ $# -eq 0 ]] || { printf 'Usage: tools/check-public.sh [--skip-gui]\n' >&2; exit 2; }

cd "$PROJECT_ROOT"

git diff --check
jq -e . policy/limesdr-mini-v2-test-policy.json >/dev/null
jq -e . policy/limejig-result-v1.schema.json >/dev/null
jq -e \
  '.sample_data == true and .synthetic == true and .record_complete == true and (.dut_id | startswith("SAMPLE-"))' \
  examples/test-data/good/summary.json \
  examples/test-data/bad/summary.json >/dev/null
[[ -s docs/rendered/limejig-v0-schematic.pdf ]]
[[ -s docs/rendered/limejig-v0-pcb-3d-top.png ]]

while IFS= read -r -d '' script; do
  bash -n "$script"
done < <(find tools -type f -name '*.sh' -print0)
dash -n host/kiosk/limejig-kiosk-session
dash -n host/kiosk/limejig-kiosk-run

mkdir -p build/public-pycache
export PYTHONPYCACHEPREFIX="${PROJECT_ROOT}/build/public-pycache"
python3 -m py_compile \
  firmware/rp2040/tools/lime_analog_probe.py \
  firmware/rp2040/tools/verify_lime_firmware.py \
  host/cli/limejig \
  host/cli/limejig-batch-dut \
  host/cli/limejig-factory-clear \
  host/cli/limejig-ft601-recover \
  host/cli/limejig-guarded-check \
  host/cli/limejig-onboard-plateau \
  host/cli/limejig-qspi-restore \
  host/cli/limejig-vco-range \
  host/python/limejig_runtime/__init__.py \
  host/python/limejig_runtime/policy.py \
  host/python/limejig_runtime/records.py

export PYTHONPATH="${PROJECT_ROOT}/host/python"
python3 -c 'from limejig_runtime.records import self_test; self_test()'
host/cli/limejig-batch-dut --self-test
host/cli/limejig-factory-clear --self-test
host/cli/limejig-ft601-recover --help >/dev/null
host/cli/limejig-onboard-plateau --self-test
host/cli/limejig-qspi-restore --help >/dev/null

if rg -n -i \
  'tty0x00|@[a-z0-9.-]*gmail\.com|id_rsa|192\.168\.|10\.42\.|/home/task00|CT26[0-9]{10}' \
  --glob '!tools/check-public.sh' .; then
  printf 'ERROR: prohibited private identifier or path detected\n' >&2
  exit 1
fi

if [[ $SKIP_GUI -eq 0 ]]; then
  cmake -S host/gui -B "$GUI_BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
  cmake --build "$GUI_BUILD_DIR"
  gui_home="${GUI_BUILD_DIR}/self-test-home"
  rm -rf "$gui_home"
  mkdir -p "$gui_home"
  env HOME="$gui_home" QT_QPA_PLATFORM=offscreen \
    "$GUI_BUILD_DIR/limejig-gui" --self-test
  env HOME="$gui_home" LIMEJIG_TRANSLATION_DIR="$GUI_BUILD_DIR" QT_QPA_PLATFORM=offscreen \
    "$GUI_BUILD_DIR/limejig-gui" --self-test --language zh_CN
fi

printf 'PASS: public source checks completed\n'
