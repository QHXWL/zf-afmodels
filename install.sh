#!/usr/bin/env bash
# zf-afmodels — full install + build script.
#
#   1. Pulls the parent repo (YCX81/expeed7-models, sparse: optimized_models
#      + e7_weights) — models are never tracked in this repo's git history.
#   2. Optionally regenerates src/zf_afmodels_payload.h from a stock EG.
#   3. Stages src/ into the Fenestra tree and builds zf-afmodels.wlm.
#   4. Runs the host test suite (unless --skip-tests).
#   5. Optionally installs .wlm + weights to an SD card (--card PATH).
#
# Parent repo: https://github.com/YCX81/expeed7-models
#
# Env overrides: FENESTRA_LINK81, ZF_EG, TOOLCHAIN_BIN, WEIGHTS_DIR, PARENT_URL
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
PARENT_URL="${PARENT_URL:-https://github.com/YCX81/expeed7-models}"
FENESTRA_LINK81="${FENESTRA_LINK81:-$ROOT/../zf-fw/repos/fenestra/Fenestra-link81}"
ZF_EG="${ZF_EG:-$ROOT/../zf-fw/firmware/qemu-inputs/eg2110_030100.bi}"
TOOLCHAIN_BIN="${TOOLCHAIN_BIN:-/Users/sager/GitHub/.toolchains/aarch64-unknown-linux-gnu/bin}"
IDENTITY="6891edd22d9a40042e4718480d29082682bbd12aea172c51f4f164b97f74fe08"

SKIP_PULL=0; SKIP_TESTS=0; REGEN=0; CARD=""
for arg in "$@"; do
  case "$arg" in
    --skip-pull) SKIP_PULL=1 ;;
    --skip-tests) SKIP_TESTS=1 ;;
    --regen-header) REGEN=1 ;;
    --card) CARD="__REQUIRED__" ;;
    --card=*) CARD="${arg#--card=}" ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done
if [ "$CARD" = "__REQUIRED__" ]; then echo "--card needs a path: --card=/Volumes/<card>" >&2; exit 2; fi

step() { printf '\n== %s\n' "$*"; }

# --- 1. Pull parent repo (sparse) -------------------------------------------
WEIGHTS_DIR="${WEIGHTS_DIR:-}"
if [ -z "$WEIGHTS_DIR" ]; then
  for cand in "$ROOT/../zf-fw/repos/re-and-models/expeed7-models" "$ROOT/.weights/expeed7-models"; do
    if [ -f "$cand/optimized_models/ipu/PCNNP700.BIN" ]; then WEIGHTS_DIR="$cand"; break; fi
  done
fi
if [ -z "$WEIGHTS_DIR" ]; then
  WEIGHTS_DIR="$ROOT/.weights/expeed7-models"
  step "Cloning parent repo (sparse: optimized_models + e7_weights)"
  mkdir -p "$(dirname "$WEIGHTS_DIR")"
  git clone --depth 1 --filter=blob:none --sparse "$PARENT_URL" "$WEIGHTS_DIR"
  git -C "$WEIGHTS_DIR" sparse-checkout set optimized_models e7_weights
elif [ "$SKIP_PULL" -eq 0 ] && git -C "$WEIGHTS_DIR" rev-parse --git-dir >/dev/null 2>&1; then
  step "Updating parent repo in $WEIGHTS_DIR"
  git -C "$WEIGHTS_DIR" pull --ff-only || echo "warning: pull failed, using local copy"
else
  step "Using existing parent clone at $WEIGHTS_DIR (--skip-pull or not a git checkout)"
fi
OPT="$WEIGHTS_DIR/optimized_models"
for f in ipu/PCNNP700.BIN ipu/PCNNP740.BIN ipu/PCNNP744_V4.BIN ipu/PCNNP750.BIN ipu/PCNNP754.BIN \
         neupro_s/QDATA_ANI_V2.BIN neupro_s/QDATA_VEH_V2.BIN; do
  [ -f "$OPT/$f" ] || { echo "missing weight file: $OPT/$f" >&2; exit 1; }
done
echo "weights OK: $OPT"

# --- 2. Optional header regeneration ----------------------------------------
if [ "$REGEN" -eq 1 ]; then
  step "Regenerating src/zf_afmodels_payload.h from $ZF_EG"
  python3 "$ROOT/tools/generate_payload.py" --eg "$ZF_EG" --output "$ROOT/src/zf_afmodels_payload.h"
fi

# --- 3. Stage + build ---------------------------------------------------------
step "Staging src/ into Fenestra tree and building"
mkdir -p "$FENESTRA_LINK81/modules/zf-afmodels"
cp "$ROOT/src/module.c" "$ROOT/src/zf_afmodels_payload.h" "$ROOT/src/zf_sel.h" \
   "$FENESTRA_LINK81/modules/zf-afmodels/"
export PATH="$TOOLCHAIN_BIN:$PATH"
rm -rf "$FENESTRA_LINK81/build/zf-afmodels-wlm"
python3 "$FENESTRA_LINK81/host/build_sdk_module.py" \
  "$FENESTRA_LINK81/modules/zf-afmodels/module.c" \
  --id zf-afmodels --target zf-c301 --optimize s \
  --output-dir "$FENESTRA_LINK81/build/zf-afmodels-wlm" >/dev/null
mkdir -p "$ROOT/build/zf-afmodels-wlm"
cp "$FENESTRA_LINK81/build/zf-afmodels-wlm/zf-afmodels.wlm" "$ROOT/build/zf-afmodels-wlm/"
WLM="$ROOT/build/zf-afmodels-wlm/zf-afmodels.wlm"
python3 - "$FENESTRA_LINK81" "$WLM" "$IDENTITY" <<'PY'
import sys, pathlib
sys.path.insert(0, sys.argv[1] + "/host")
from module_header import validate_package
p = pathlib.Path(sys.argv[2]).read_bytes()
info = validate_package(p, bytes.fromhex(sys.argv[3]))
print(f"package validated: {info['package_bytes']} bytes, {info['segments']} segments, {info['relocations']} relocations")
PY
shasum -a 256 "$WLM"

# --- 4. Host tests ------------------------------------------------------------
if [ "$SKIP_TESTS" -eq 0 ]; then
  step "Running host test suite"
  (cd "$ROOT" && ZF_AFMODELS_WEIGHTS="$OPT" FENESTRA_LINK81="$FENESTRA_LINK81" ZF_EG="$ZF_EG" \
    python3 -m unittest tests.test_zf_afmodels_module 2>&1 | tail -n 5)
fi

# --- 5. Optional card install ---------------------------------------------------
if [ -n "$CARD" ]; then
  DEST="$CARD/FENESTRA"
  [ -d "$DEST" ] || { echo "no FENESTRA folder at $DEST" >&2; exit 1; }
  step "Installing to card: $DEST"
  cp -X "$WLM" "$DEST/"
  for f in PCNNP700 PCNNP740 PCNNP744_V4 PCNNP744_V3 PCNNP744_V2 PCNNP744_V3_CAL PCNNP750 PCNNP754; do
    cp -X "$OPT/ipu/$f.BIN" "$DEST/"
  done
  cp -X "$OPT/ipu/PCNNP750_CAL.BIN" "$DEST/"
  cp -X "$OPT/neupro_s/QDATA_ANI_V2.BIN" "$OPT/neupro_s/QDATA_VEH_V2.BIN" \
        "$OPT/neupro_s/QDATA_ANI.BIN" "$OPT/neupro_s/QDATA_VEH.BIN" \
        "$OPT/neupro_s/QDATA_ANI_CAL.BIN" "$OPT/neupro_s/QDATA_VEH_CAL.BIN" \
        "$OPT/neupro_s/BIRDNP.BIN" "$OPT/neupro_s/FACENP_V2.BIN" "$OPT/neupro_s/FACENP.BIN" "$DEST/"
  cp -X "$OPT/arm64/LAND5MDL.BIN" "$OPT/arm64/FACEMDL_A1A.BIN" "$DEST/"
  find "$DEST" -name '._*' -delete
  sync
  echo "on-card .wlm:"
  shasum -a 256 "$DEST/zf-afmodels.wlm"
fi

step "Done. Artifact: $WLM"
