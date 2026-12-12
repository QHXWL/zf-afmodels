# How to build, test, and stage zf-afmodels

Build the `.wlm`, run the host simulation suite, and stage module + weights
onto an SD card. For first-time users, the [Tutorial](tutorial-first-load.md)
is the shorter path.

## Prerequisites

- Fenestra Zf tree with `host/build_sdk_module.py` (profile `zf-c301`);
  default `../zf-fw/repos/fenestra/Fenestra-link81`, override with
  `FENESTRA_LINK81`.
- Stock Zf C3.01 EG payload you extracted yourself (`--eg` /
  `ZF_EG`; default `../zf-fw/firmware/qemu-inputs/eg2110_030100.bi`).
- AArch64 cross toolchain (`aarch64-linux-gnu-gcc`) on `PATH`.
- Optimized weights from the parent repo
  ([YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)
  `optimized_models/`, or the release zip) for tests and card staging.
- Hardware: Zf C3.01 with Fenestra link81 core installed, exFAT card.

## Build

> **One-command path:** `./install.sh` from the repo root pulls the parent
> repo (YCX81/expeed7-models, sparse), stages + builds, runs the test
> suite, and with `--card=/Volumes/<card>` also installs module + weights
> to the card. The manual steps below are exactly what it runs.


The Fenestra builder requires in-tree source and output directories, so
stage `src/` into the Fenestra tree first (same pattern as the other
QHXWL module repos):

```sh
export FENESTRA_LINK81=../zf-fw/repos/fenestra/Fenestra-link81

# regenerate the payload header from your EG (optional; committed header is current)
python3 tools/generate_payload.py \
  --eg ../zf-fw/firmware/qemu-inputs/eg2110_030100.bi \
  --output src/zf_afmodels_payload.h

mkdir -p $FENESTRA_LINK81/modules/zf-afmodels
cp src/module.c src/zf_afmodels_payload.h src/zf_sel.h \
   $FENESTRA_LINK81/modules/zf-afmodels/

PATH="/path/to/aarch64/toolchain/bin:$PATH" \
python3 $FENESTRA_LINK81/host/build_sdk_module.py \
  $FENESTRA_LINK81/modules/zf-afmodels/module.c \
  --id zf-afmodels --target zf-c301 --optimize s \
  --output-dir $FENESTRA_LINK81/build/zf-afmodels-wlm

mkdir -p build/zf-afmodels-wlm
cp $FENESTRA_LINK81/build/zf-afmodels-wlm/zf-afmodels.wlm build/zf-afmodels-wlm/
shasum -a 256 build/zf-afmodels-wlm/zf-afmodels.wlm
```

Expected: `zf-afmodels.wlm` builds clean under `-Wall -Wextra -Werror
-Wconversion -Wshadow`. Validate the package:

```sh
python3 -c "
import sys; sys.path.insert(0, '$FENESTRA_LINK81/host')
from module_header import validate_package
import pathlib
p = pathlib.Path('build/zf-afmodels-wlm/zf-afmodels.wlm').read_bytes()
print(validate_package(p, bytes.fromhex(
  '6891edd22d9a40042e4718480d29082682bbd12aea172c51f4f164b97f74fe08')))"
```

## Test

```sh
ZF_AFMODELS_WEIGHTS=../zf-fw/repos/re-and-models/expeed7-models/optimized_models \
python3 -m unittest tests.test_zf_afmodels_module -v
```

18 host scenarios run against a simulated work/DSP area built from the real
EG (apply, small staging buffer, bird/auto variants, bad slot word, bad
refiner, QDATA lazy-patch timing, QDATA runtime-mutated band, stock toggle,
watchdog re-apply, corrupt/long files, short QDATA, missing file, unknown
RAM, not-loaded, STOP restore, preimage mismatch), plus header-regen and
`.wlm` build tests. Tests skip cleanly when EG/weights/toolchain are absent.

## Stage onto a card

```sh
C="/Volumes/<card>/FENESTRA"
W=path/to/expeed7-models/optimized_models   # from the fork

cp -X build/zf-afmodels-wlm/zf-afmodels.wlm "$C/"
for f in PCNNP700 PCNNP740 PCNNP744_V4 PCNNP744_V3 PCNNP744_V2 PCNNP744_V3_CAL PCNNP750 PCNNP754; do
  cp -X "$W/ipu/$f.BIN" "$C/"
done
cp -X "$W/neupro_s/QDATA_ANI_V2.BIN" "$W/neupro_s/QDATA_VEH_V2.BIN" \
      "$W/neupro_s/QDATA_ANI.BIN" "$W/neupro_s/QDATA_VEH.BIN" \
      "$W/neupro_s/QDATA_ANI_CAL.BIN" "$W/neupro_s/QDATA_VEH_CAL.BIN" \
      "$W/neupro_s/BIRDNP.BIN" "$W/neupro_s/FACENP_V2.BIN" "$W/neupro_s/FACENP.BIN" "$C/"
cp "$W/ipu/PCNNP750_CAL.BIN" "$W/arm64/LAND5MDL.BIN" "$W/arm64/FACEMDL_A1A.BIN" "$C/"
find "$C" -name '._*' -delete   # macOS AppleDouble breaks Fenestra discovery
sync
```

`cp -X` (no extended attributes) matters: a leftover `._*.wlm` makes
Fenestra report a directory error. Verify hashes for anything you copied.

## Verify on the camera

1. Insert the card, **power-cycle** the camera (modules load at boot).
2. Fenestra → **AF Subject Models**: expect `Optimized 7/11, 4 staged inactive`
   (Bird V4 + Auto v2 defaults).
3. Optionally confirm over Fenestra USB Debug (FXP2, read-only RTOS): DRAM
   windows at each PCNN `dst+hoff` match the optimized payloads, and QDATA
   windows match the chosen variant with seg+0x38 patch words applied.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Row reads `No file (stock)` | Weight file missing/misnamed on card — check exact names in [Reference](reference-module.md) |
| `Bad file (stock kept)` | Z8M1 checks failed (slot/model/CRC/EOF) — wrong file for that row, or truncated copy |
| `RAM not stock (skipped)` | DRAM region matches neither stock form nor this module's bytes (e.g. firmware recopied after a mode change and watchdog has not re-applied yet, or a foreign write). Open the module page / wait for the 2 s watchdog; if it persists, power-cycle |
| `Verify failed -> stock` | Post-write CRC mismatch; module auto-restored stock. Retry via Status row; if repeated, check card reads |
| Module absent from Fenestra menu | `.wlm` not in `FENESTRA/`, an AppleDouble `._zf-afmodels.wlm` is present, or firmware is not C3.01 (identity `6891edd2…` gate) |
| `Firmware mismatch (need C3.01)` | Native-helper preimage check failed — wrong firmware/core build |
