#!/usr/bin/env bash
# zf-afmodels: full install + build. Runs from a fresh clone on macOS or Linux.
#
#   1. Checks tools (--install-deps installs the AArch64 compiler).
#   2. Downloads the models from the parent repo YCX81/expeed7-models into
#      .weights/ and verifies them against the parent's SHA256SUMS.txt.
#   3. Downloads the Fenestra SDK (WonderLantern/Fenestra) into .deps/.
#   4. Builds build/zf-afmodels-wlm/zf-afmodels.wlm.
#   5. Runs the tests (--skip-tests to skip).
#   6. With --card=PATH, copies the module and models to PATH/FENESTRA.
#
# Models and the SDK are downloaded from their own repos; neither is
# redistributed here.
set -euo pipefail

usage() {
  cat <<'USAGE'
usage: ./install.sh [options]
  --card=PATH      copy module + models to PATH/FENESTRA (the SD card root)
  --install-deps   install the AArch64 compiler (Homebrew or apt)
  --skip-pull      work offline with the already downloaded .weights/ and .deps/
  --skip-tests     build only
  --eg=PATH        stock Zf C3.01 eg2110_030100.bi (optional, enables simulation tests)
  --regen-header   regenerate src/zf_afmodels_payload.h from --eg
env: PARENT_URL PARENT_REF WEIGHTS_DIR FENESTRA_URL FENESTRA_REF FENESTRA_LINK81
     ZF_EG TOOLCHAIN_BIN
USAGE
}

ROOT="$(cd "$(dirname "$0")" && pwd)"
PARENT_URL="${PARENT_URL:-https://github.com/YCX81/expeed7-models}"
PARENT_REF="${PARENT_REF:-ba7270a658793eb3cb0d1136e5aa2241d54ccb0c}"
FENESTRA_URL="${FENESTRA_URL:-https://github.com/WonderLantern/Fenestra}"
FENESTRA_REF="${FENESTRA_REF:-67ca45f4a6d49a095ddf7ddb1dccd5954a56c780}"
ZF_EG="${ZF_EG:-}"
IDENTITY="6891edd22d9a40042e4718480d29082682bbd12aea172c51f4f164b97f74fe08"

SKIP_PULL=0; SKIP_TESTS=0; REGEN=0; DEPS=0; CARD=""
for arg in "$@"; do
  case "$arg" in
    --skip-pull) SKIP_PULL=1 ;;
    --skip-tests) SKIP_TESTS=1 ;;
    --regen-header) REGEN=1 ;;
    --install-deps) DEPS=1 ;;
    --card=?*) CARD="${arg#--card=}" ;;
    --eg=?*) ZF_EG="${arg#--eg=}" ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown argument: $arg" >&2; usage >&2; exit 2 ;;
  esac
done

step() { printf '\n== %s\n' "$*"; }
die() { echo "error: $*" >&2; exit 1; }

# Fail before downloading anything if the card is wrong.
[ -z "$CARD" ] || [ -d "$CARD/FENESTRA" ] || die "no FENESTRA folder at $CARD (install the Fenestra core first)"
[ -z "$ZF_EG" ] || [ -f "$ZF_EG" ] || die "no firmware payload at $ZF_EG"

# --- 1. Tools ----------------------------------------------------------------
[ -z "${TOOLCHAIN_BIN:-}" ] || export PATH="$TOOLCHAIN_BIN:$PATH"
have_compiler() {
  { command -v clang && command -v ld.lld; } >/dev/null 2>&1 ||
  { command -v aarch64-linux-gnu-gcc && command -v aarch64-linux-gnu-ld; } >/dev/null 2>&1
}
step "Checking tools"
command -v git >/dev/null || die "git is required"
command -v python3 >/dev/null || die "python3 is required"
python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' || die "python3 3.11 or later is required"
if ! have_compiler; then
  [ "$DEPS" -eq 1 ] || die "no AArch64 compiler; re-run with --install-deps (or set TOOLCHAIN_BIN)"
  if command -v brew >/dev/null; then
    brew tap messense/macos-cross-toolchains
    brew install aarch64-unknown-linux-gnu
  elif command -v apt-get >/dev/null; then
    sudo apt-get update
    sudo apt-get install -y gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu
  else
    die "install aarch64-linux-gnu-gcc (or clang + ld.lld) yourself"
  fi
  have_compiler || die "compiler still not on PATH; set TOOLCHAIN_BIN"
fi
echo "tools OK"

# fetch URL DIR COMMIT [sparse dirs...]
fetch() {
  local url="$1" dir="$2" ref="$3"; shift 3
  if [ "$SKIP_PULL" -eq 1 ]; then
    [ -d "$dir" ] || die "--skip-pull but $dir does not exist"
    return
  fi
  if [ ! -d "$dir/.git" ]; then
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
  fi
  git -C "$dir" remote set-url origin "$url"
  if [ "$#" -gt 0 ]; then git -C "$dir" sparse-checkout set "$@"; fi
  if [ "$(git -C "$dir" rev-parse -q --verify HEAD || true)" != "$ref" ]; then
    git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$ref"
    git -C "$dir" checkout -q --detach FETCH_HEAD
  fi
}

# --- 2. Models from the parent repo ------------------------------------------
if [ -n "${WEIGHTS_DIR:-}" ]; then
  step "Using models in $WEIGHTS_DIR"
else
  WEIGHTS_DIR="$ROOT/.weights/expeed7-models"
  step "Downloading models from $PARENT_URL (${PARENT_REF:0:7})"
  fetch "$PARENT_URL" "$WEIGHTS_DIR" "$PARENT_REF" optimized_models
fi
python3 - "$WEIGHTS_DIR" <<'PY'
import hashlib, pathlib, sys
root = pathlib.Path(sys.argv[1])
count = 0
for line in (root / "SHA256SUMS.txt").read_text().splitlines():
    parts = line.split(maxsplit=1)
    if len(parts) != 2:
        continue
    want, name = parts[0], parts[1].lstrip("*").removeprefix("./")
    if not (name.startswith("optimized_models/") and name.endswith(".BIN")):
        continue
    path = root / name
    if not path.is_file():
        sys.exit(f"error: missing model {name}")
    if hashlib.sha256(path.read_bytes()).hexdigest() != want:
        sys.exit(f"error: checksum mismatch {name}")
    count += 1
if count < 20:
    sys.exit(f"error: only {count} models listed in SHA256SUMS.txt, expected 20")
print(f"{count} models verified")
PY
OPT="$WEIGHTS_DIR/optimized_models"

# --- 3. Fenestra SDK ----------------------------------------------------------
if [ -n "${FENESTRA_LINK81:-}" ]; then
  step "Using Fenestra tree $FENESTRA_LINK81"
else
  FENESTRA_LINK81="$ROOT/.deps/Fenestra"
  step "Downloading Fenestra SDK from $FENESTRA_URL (${FENESTRA_REF:0:7})"
  fetch "$FENESTRA_URL" "$FENESTRA_LINK81" "$FENESTRA_REF"
fi
[ -f "$FENESTRA_LINK81/host/build_sdk_module.py" ] || die "no Fenestra SDK at $FENESTRA_LINK81"

if [ "$REGEN" -eq 1 ]; then
  [ -n "$ZF_EG" ] || die "--regen-header needs --eg=PATH"
  step "Regenerating src/zf_afmodels_payload.h"
  python3 "$ROOT/tools/generate_payload.py" --eg "$ZF_EG" --output "$ROOT/src/zf_afmodels_payload.h"
fi

# --- 4. Build -----------------------------------------------------------------
step "Building zf-afmodels.wlm"
STAGE="$FENESTRA_LINK81/modules/zf-afmodels"
OUT="$FENESTRA_LINK81/build/zf-afmodels-wlm"
mkdir -p "$STAGE"
cp "$ROOT"/src/module.c "$ROOT"/src/*.h "$STAGE/"
rm -rf "$OUT"
python3 "$FENESTRA_LINK81/host/build_sdk_module.py" "$STAGE/module.c" \
  --id zf-afmodels --target zf-c301 --optimize s --output-dir "$OUT" >/dev/null
DIST="$ROOT/build/zf-afmodels-wlm"
mkdir -p "$DIST"
cp "$OUT/zf-afmodels.wlm" "$DIST/"
WLM="$DIST/zf-afmodels.wlm"
python3 - "$FENESTRA_LINK81" "$WLM" "$IDENTITY" <<'PY'
import hashlib, pathlib, sys
sys.path.insert(0, sys.argv[1] + "/host")
from module_header import validate_package
p = pathlib.Path(sys.argv[2])
data = p.read_bytes()
info = validate_package(data, bytes.fromhex(sys.argv[3]))
print(f"package validated: {info['package_bytes']} bytes, {info['segments']} segments, {info['relocations']} relocations")
line = f"{hashlib.sha256(data).hexdigest()}  {p.name}\n"
(p.parent / "SHA256SUMS.txt").write_text(line)
print(line, end="")
PY

# --- 5. Tests -----------------------------------------------------------------
if [ "$SKIP_TESTS" -eq 0 ]; then
  step "Running tests"
  [ -n "$ZF_EG" ] || echo "note: no --eg=PATH, firmware simulation tests may be skipped"
  (
    cd "$ROOT"
    export ZF_AFMODELS_WEIGHTS="$OPT" FENESTRA_LINK81
    [ -z "$ZF_EG" ] || export ZF_EG
    python3 -m unittest tests.test_zf_afmodels_module
  )
fi

# --- 6. Card ------------------------------------------------------------------
if [ -n "$CARD" ]; then
  DEST="$CARD/FENESTRA"
  step "Installing to $DEST"
  # macOS: -X stops AppleDouble files, which break Fenestra discovery.
  copy() { if [ "$(uname)" = Darwin ]; then cp -X "$@"; else cp "$@"; fi; }
  copy "$WLM" "$OPT"/ipu/*.BIN "$OPT"/neupro_s/*.BIN "$OPT"/arm64/*.BIN "$DEST/"
  find "$DEST" -name '._*' -delete
  sync
  cmp "$WLM" "$DEST/zf-afmodels.wlm" || die "card copy of the module differs"
  echo "installed; eject the card and power-cycle the camera"
fi

step "Done: $WLM"
