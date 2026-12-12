# Optimized AF subject models (`zf-afmodels.wlm`) — Nikon Zf C3.01

> **Parent repository:** [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models), the source of the optimized weights this module loads. Weights are **not** included in this repository or its releases (the parent has no license file); `install.sh` downloads them from the parent.

## Install

```sh
git clone https://github.com/QHXWL/zf-afmodels
cd zf-afmodels
./install.sh --install-deps --card="/Volumes/<card>"
```

This installs the AArch64 compiler if it is missing, downloads and verifies the
models from the parent repo, downloads the Fenestra SDK, builds the module,
runs the tests and copies everything to the card. Leave out `--card` to build
only. The card needs the Fenestra link81 core already installed. Run
`./install.sh --help` for all options.

This is a card-loaded Fenestra module for the Nikon Zf C3.01 (link81 core). It swaps the EXPEED 7 subject-detection networks for the "optimized" weights from [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models). The Nikon firmware bytes in SPI-NOR are not changed. The module only rewrites the copies that the firmware places in DRAM at boot.

> **Use v0.3.1 or later.** Earlier builds overwrite the camera's working data in the Auto models, and the camera can lock up with Auto subject detection.
>
> **Status: hardware-tested (partial).** Host simulation (19 scenarios, ASan/UBSan) passes. On a real Zf (2026-12-12) an earlier build applied all seven models, but copied each whole `QDATA` file over the camera's working addresses; with Auto subject detection the box lagged and the camera locked up. This build writes only the `QDATA` weight ranges; on the same camera, Auto detection stays smooth with it (2026-12-12). See [Limits](#limits).

## Key highlights

- **Hardware-verified weight swap** (2026-12-12): all 5 PCNN detectors + both NeuPro Auto detectors apply and persist on a real Zf — module menu `Optimized 7/11`, FXP2 DRAM reads byte-identical to optimized+patched expected (VEH: 0 diffs over the full container).
- **Zero firmware modification:** only the DRAM copies Nikon already loads are overwritten; the Stock setting restores the NOR bytes; after power-off the camera loads stock again by itself.
- **Fail-safe gates:** whole-file Z8M1 validation (magic/version/slot/model/CRCs/EOF), write-only-over-known-bytes, post-write CRC verify with auto-restore, 2 s watchdog re-apply.
- **Leaves the camera's words alone:** in the two Auto (`QDATA`) models, only the weight, bias and limit ranges are read, written and verified; the command tables the camera writes into are never touched.
- **Refiners honestly inactive:** BIRDNP/FACENP/ARM64 models are validated but not applied — stock firmware has no consumer for them on Zf or Z8.

## Repository layout

```
zf-afmodels/
├── src/                    module.c, generated payload header, .sel engine
├── tools/                  generate_payload.py (EG-derived constants)
├── tests/                  host harness (18 scenarios, ASan/UBSan) + runner
├── optimized_models/       weights layout (ipu/ neupro_s/ arm64/) — see its README; `install.sh` downloads the weights from the parent repo
├── benchmarks/             hardware-verification probe reports (2026-12-12)
└── docs/                   tutorial / how-to / reference / explanation
```

## Hardware verification (2026-12-12)

| Check | Result |
|---|---|
| PCNN 700/740/744-V4/750/754 DRAM windows | optimized payloads, persistent across sessions (FXP2 reads) |
| QDATA VEH full-region diff vs optimized (earlier whole-file build) | 0 differing bytes |
| QDATA ANI full-region diff (earlier whole-file build) | the camera had written its own words again (`seg+0x38`, 478 bytes of command tables) |
| Module menu | `Optimized 7/11, 4 staged inactive` |
| Host suite | 18 scenarios pass (ASan/UBSan), package validates |

Evidence: [benchmarks/2026-12-12-hw-first-run/](benchmarks/2026-12-12-hw-first-run/README.md).
Still open: whether the NPU re-reads DRAM copies per inference (AF behaviour test).


The optimized weights live in the parent repo and are **not** bundled here
(it has no license file). This module is the camera loader for them:
no loader existed upstream (YCX81's Fenestra-Z8 port is emulation-only).

## Documentation

- [Tutorial: first load](docs/tutorial-first-load.md) — copy to card, boot, confirm `Optimized 7/11`
- [How-to: build, test, stage](docs/howto-build-test-stage.md) — build via the Fenestra tree, run the 18-scenario host suite, stage and verify
- [Reference: module](docs/reference-module.md) — model table, file-validation rules, menu controls, status texts
- [Explanation: how it works](docs/explanation-how-it-works.md) — DRAM-overwrite design, how Auto mode uses the models, putting new weights in, trade-offs

## How it works

| Model | Stock loader | DRAM destination | Card file |
|---|---|---|---|
| People (PCNNP 700) | `0x40C9BB60` incremental | work + `0x000000` + 0xF0 | `PCNNP700.BIN` |
| Animal (740) | 〃 | work + `0x1C0000` + 0xB0 | `PCNNP740.BIN` |
| Vehicle (750) | 〃 | work + `0x2E0000` + 0xB0 | `PCNNP750.BIN` |
| Bird (744) | 〃 | work + `0x560000` + 0xB0 | `PCNNP744_V4.BIN` (default), `_V3`, `_V2`, `_V3_CAL` |
| Mode 6 (754) | 〃 | work + `0x6E0000` + 0xB0 | `PCNNP754.BIN` |
| Auto: animal (NeuPro) | `0x40C930E8` DSP | dsp + `0xDF0000` | `QDATA_ANI_V2.BIN` (default), `_ANI`, `_ANI_CAL` |
| Auto: vehicle (NeuPro) | 〃 | dsp + `0xC70000` | `QDATA_VEH_V2.BIN` (default), `_VEH`, `_VEH_CAL` |

- `work = [0x0A02FB3FA8] + [[0x0A02FB4028] + 0x80]`
- `dsp = [0x0A02F94210]`

`generate_payload.py` takes every address, size, header offset and stock CRC32 from the stock EG (`eg2110_030100.bi`). It also checks each code anchor before it writes `zf_afmodels_payload.h`.

The PCNNP files use the repo's 64-byte `Z8M1` wrapper. The module checks the magic, version, **slot word @+0x08**, payload length, payload CRC field, **model word @+0x20**, hold-off, header CRC, and that the file ends exactly at the end of the payload (slot/model expectations are per-model constants verified against the upstream files on 2026-12-12). Then it writes the payload behind Nikon's own PCNNP header, which stays in DRAM. The QDATA files are raw XM6NeuPro containers of the stock size; for these only the size, the first-64-byte header CRC and EOF are checked — the optimized payload CRC cannot be derived from the stock EG, so it is not pinned (any same-size container with a stock header passes; see Limits).

## Install

1. Get the weights from `expeed7-models/optimized_models/`. They are **not bundled** here, and that repo has no license file.
2. Copy them into `FENESTRA/` on the card under these exact names:

   | Card name | Repo path |
   |---|---|
   | `PCNNP700.BIN` | `ipu/PCNNP700.BIN` |
   | `PCNNP740.BIN` | `ipu/PCNNP740.BIN` |
   | `PCNNP744_V4.BIN` | `ipu/PCNNP744_V4.BIN` (default bird profile) |
   | `PCNNP744_V3.BIN` | `ipu/PCNNP744_V3.BIN` |
   | `PCNNP744_V2.BIN` | `ipu/PCNNP744_V2.BIN` |
   | `PCNNP744_V3_CAL.BIN` | `ipu/PCNNP744_V3_CAL.BIN` |
   | `PCNNP750.BIN` | `ipu/PCNNP750.BIN` |
   | `PCNNP754.BIN` | `ipu/PCNNP754.BIN` |
   | `QDATA_ANI_V2.BIN` | `neupro_s/QDATA_ANI_V2.BIN` (default auto profile) |
   | `QDATA_VEH_V2.BIN` | `neupro_s/QDATA_VEH_V2.BIN` |
   | `QDATA_ANI.BIN` | `neupro_s/QDATA_ANI.BIN` |
   | `QDATA_VEH.BIN` | `neupro_s/QDATA_VEH.BIN` |
   | `QDATA_ANI_CAL.BIN` / `QDATA_VEH_CAL.BIN` | `neupro_s/…_CAL.BIN` (calibrated variant) |

   You can leave out any file you don't want. That model then stays stock and shows "No file (stock)".
3. Copy `zf-afmodels.wlm` into `FENESTRA/` too.
4. On macOS, copy with `cp -X` and then delete any AppleDouble files. If a `._*.wlm` is left on the card, Fenestra reports "dir entry" error 1.

```sh
W=.../expeed7-models/optimized_models; C=/Volumes/NIKON_ZF/FENESTRA
cp -X build/zf-afmodels-wlm/zf-afmodels.wlm "$C/"
for f in PCNNP700 PCNNP740 PCNNP744_V4 PCNNP744_V3 PCNNP744_V2 PCNNP744_V3_CAL PCNNP750 PCNNP754; do cp -X "$W/ipu/$f.BIN" "$C/"; done
cp -X "$W/neupro_s/QDATA_ANI_V2.BIN" "$W/neupro_s/QDATA_VEH_V2.BIN" "$W/neupro_s/QDATA_ANI.BIN" "$W/neupro_s/QDATA_VEH.BIN" "$W/neupro_s/QDATA_ANI_CAL.BIN" "$W/neupro_s/QDATA_VEH_CAL.BIN" "$C/"
find "$C" -name '._*' -delete; dot_clean -m "$C" 2>/dev/null || true
```

## Menu (`Fenestra → AF Subject Models`)

- **Detection models**: `Stock` or `Optimized` (the default). `Stock` puts the SPI-NOR bytes back right away.
- **Bird model**: `v4 pose-balanced (rec.)` (default), `v3 low false-positive`, `v2 high recall`, or `v3 calibrated`.
- **Auto models**: `v2 (recommended)` (default), `v1`, or `v1 calibrated` (both NeuPro detectors switch together). These take effect while **Detection models** is `Optimized`.
- **Face refiner**: `v2 (default)` or `v1` — validation only, see below.
- **Refiner rows** (Bird refiner, Face refiner, Landmarks, Face Re-ID): these
  upstream files are **validated only** — the module checks their headers and
  payload CRCs but writes nothing to firmware, because stock Zf firmware has
  no consumer for them (custom `Z8BN`/`Z8NP` NeuPro containers and raw ARM64
  blobs; no call-site exists on Zf or Z8). Their status reads
  `Validated (inactive)` when the card file is correct. Copy `BIRDNP.BIN`,
  `FACENP_V2.BIN` (or `FACENP.BIN`), `LAND5MDL.BIN` and `FACEMDL_A1A.BIN`
  into `FENESTRA/` alongside the detector files.
- **Status**: shows a summary. Select it to refresh.
- **One row per model**: shows that model's status:
  - `Optimized`
  - `Stock`
  - `No file (stock)`
  - `Bad file (stock kept)`
  - `Not loaded yet`
  - `RAM not stock (skipped)`
  - `Card I/O error`
  - `Verify failed -> stock`
  - `Restore FAILED`

## Safety design

- **Writes only over known bytes.** An area is written only if its DRAM CRC32 matches stock, or matches bytes this module wrote earlier. In any other case the module leaves it alone and shows `RAM not stock (skipped)`. For `QDATA` the area is the weight ranges only.
- **Checks the whole file first.** Every file is read in full and its header, length, CRC and EOF are checked before any byte goes into the work area. The bytes go into a staging buffer, never straight into the NPU area. Patches are applied in the buffer, and each region is then written with a single copy. If the 1.5 MiB buffer can't be allocated, the module stops and writes nothing.
- **Verifies after writing.** After each write, the module cleans the region to PoC and runs CRC32 over it again. If that check fails, it restores the stock bytes from SPI-NOR.
- **Restores stock on exit.** `Stock` copies the original bytes back from SPI-NOR. Module STOP (power-off) writes nothing: the modified weights are in DRAM only, and the power-off wait is too short for a restore.
- **Checks native helpers before use.** The module calls four native helpers: memcpy, card open, card read and card close. Before declaring each one, it reads 16 bytes of its code and stops if they differ from the expected preimage.
- **Re-applies if stock bytes return.** Resume semantics (conflict #214): the PCNN dispatcher re-copies from NOR only on the cold path (mode word `*0x0A035B46B8 == 0`); the common mark-loaded resume does not re-copy. A 2 s watchdog compares up to 4 words inside the written areas and re-applies if any changed.
- **Card reads follow core rules.** Each read target is clean-invalidated first, then invalidated after DMA, as Fenestra's own card reads do.

## Limits

These points have not been verified yet:

- **Whether the NPU/DSP re-reads the DRAM copies.** A RAM dump shows the copies, but no test has confirmed that every inference reads from them rather than from an internal SRAM copy. If they don't, the module has no effect until the next reload.
- **Mixed weights while writing.** A copy takes a few milliseconds. If detection runs during that time, it can see half-old, half-new weights for one frame.
- **Accuracy.** The repo's benchmarks come from a CPU emulator. Nikon has not tested these weights.
- **Model 754.** The firmware only uses it in mode 6, and the docs disagree on whether that mode is People or Airplane. The row is labelled "Mode6 754".
- **Heap size.** It is unknown whether the RTOS heap can provide the 1.5 MiB staging buffer. Without it the module reports an error and leaves stock weights in place.
- **QDATA payload identity.** Only size + first-64-byte header CRC + EOF are checked for NeuPro files (the optimized payload CRC is not derivable from stock EG), so a same-size container with a stock header but wrong weights would be applied after the DRAM-stock CRC gate. The DRAM gate (writes only over stock/own bytes) still prevents blind corruption.
- **The camera writes into loaded `QDATA` (hardware reads 2026-12-12).** It puts each segment's own address at `seg+0x38` and working-buffer addresses into the tile command tables. The module never reads, writes or verifies those areas, so it does not depend on when the camera writes them.
- **New refiner models not included.** Upstream `BIRDNP.BIN`, `FACENP.BIN`/`_V2`, and the ARM64 `LAND5MDL`/`FACEMDL_A1A` models have no stock-firmware consumer call-site in Zf (they need new detector integration, not a weight swap), so this module does not load them. `PCNNP750_CAL.BIN` is not a separate UI variant: copy it over the card name `PCNNP750.BIN` (same Z8M1 slot/model words, passes checks).
- **Firmware version.** Only Zf C3.01 is supported. The `.wlm` identity is `6891edd2…74fe08`, so any other firmware rejects it.

## Build and test

```sh
./install.sh                                    # download, build, test
./install.sh --eg=/path/to/eg2110_030100.bi     # also run the firmware simulation
```

The simulation tests need the stock Zf C3.01 EG payload, which you extract
yourself; without it they are skipped. The manual steps are in the
[How-to](docs/howto-build-test-stage.md).

The test harness (`tests/zf_afmodels_harness.c`) builds a simulated work area and DSP area from the stock EG and fakes `core.machine`, `core.memory`, the native helpers and the UI. It runs 19 scenarios under ASan/UBSan, and in each one it compares both areas byte for byte with the expected image.

The scenarios are: apply, no staging buffer, bird v2, auto v1, bad slot word, bad refiner, qdata lazy-patch timing, qdata runtime-mutated band, camera words written before and changed after load, stock toggle, watchdog re-apply, corrupt file, file too long, short QDATA, missing file, unknown RAM, not loaded yet, stop (also injected throughout the boot pass), and preimage mismatch.
