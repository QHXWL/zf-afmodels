# zf-afmodels module reference

Complete technical reference for `zf-afmodels.wlm` (Nikon Zf C3.01, Fenestra
link81 core). For design rationale see [Explanation](explanation-how-it-works.md);
for tasks see [How-to](howto-build-test-stage.md).

## Parent repositories

| Role | Repository |
|---|---|
| This module | [QHXWL/zf-afmodels](https://github.com/QHXWL/zf-afmodels) |
| Weights fork (parent of this module's data) | [QHXWL/expeed7-models](https://github.com/QHXWL/expeed7-models) |
| Weights upstream (parent of the fork) | [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models) |
| Fenestra runtime + builder (parent tree) | WonderLantern Fenestra / Fenestra-link81 (`host/build_sdk_module.py`, profile `zf-c301`) |

Weights are **not** in this repository (upstream has no license file). Copy
them from the fork's `optimized_models/` tree to the card (see
[Tutorial](tutorial-first-load.md)).

## Models and variants

PCNN models load via the stock incremental loader's DRAM copies
(`work = [0x0A02FB3FA8] + [[0x0A02FB4028] + 0x80]`); QDATA models via the DSP
loader's copies (`dsp = [0x0A02F94210] + dst_off`). "Applied" means the
module overwrote that DRAM copy after validating the card file.

| Row | Kind | Stock container (NOR VA) | DRAM dst_off | Variants (UI order, 0 = default) |
|---|---|---|---|---|
| People 700 | PCNN | `0x42070000`, hoff `0xF0`, plen `0x13D9EC` | `0x000000` | `PCNNP700.BIN` |
| Animal 740 | PCNN | `0x42260000`, hoff `0xB0`, plen `0x11C944` | `0x1C0000` | `PCNNP740.BIN` |
| Bird 744 | PCNN | `0x42380000`, hoff `0xB0`, plen `0x178E2E` | `0x560000` | `PCNNP744_V4.BIN`, `_V3`, `_V2`, `_V3_CAL` |
| Vehicle 750 | PCNN | `0x42500000`, hoff `0xB0`, plen `0x113E7E` | `0x2E0000` | `PCNNP750.BIN` (copy `_CAL` over it for the calibrated profile) |
| Mode6 754 | PCNN | `0x42620000`, hoff `0xB0`, plen `0x1781C6` | `0x6E0000` | `PCNNP754.BIN` |
| Auto animal | QDATA | `0x41E4A730`, size `0x108770` | `0xDF0000` | `QDATA_ANI_V2.BIN`, `QDATA_ANI.BIN`, `QDATA_ANI_CAL.BIN` |
| Auto vehicle | QDATA | `0x41D4BD80`, size `0x0FE9B0` | `0xC70000` | `QDATA_VEH_V2.BIN`, `QDATA_VEH.BIN`, `QDATA_VEH_CAL.BIN` |
| Bird refiner | REFINER (validate-only) | — (no stock container) | — | `BIRDNP.BIN` |
| Face refiner | REFINER (validate-only) | — | — | `FACENP_V2.BIN`, `FACENP.BIN` |
| Landmarks | ARM64 (validate-only) | — | — | `LAND5MDL.BIN` |
| Face Re-ID | ARM64 (validate-only) | — | — | `FACEMDL_A1A.BIN` |

All constants above are generated from the stock EG by
`tools/generate_payload.py` into `src/zf_afmodels_payload.h` (generator
re-derives anchors and refuses to emit on mismatch).

## File validation (whole file staged first, never streamed into NPU RAM)

PCNN and REFINER files are `Z8M1` containers (64-byte header + payload):

| Offset | Field | Check |
|---|---|---|
| `+0x00` | magic `Z8M1` | exact |
| `+0x04` | version | `== 1` |
| `+0x08` | slot | per-model constant (700→5, 740→6, 744→0, 750→7, 754→4, BIRDNP→8, FACENP→1) |
| `+0x10` | payload length | `== plen` (per-variant for FACENP) |
| `+0x14` | payload CRC32 | `== CRC32(payload)` |
| `+0x18` | submagic | PCNN: `0`; BIRDNP: `Z8BN`; FACENP: `Z8NP` |
| `+0x1C` | hold-off word | PCNN: stock header length (`0xB0`/`0xF0`); refiners: `0x50000` |
| `+0x20` | model word | res_id (700/740/750/754) or variant № (744: 4/3/2/3, BIRDNP: 1, FACENP: 2/1) |
| `+0x3C` | header CRC32 | `== CRC32(header[0:0x3C])` |
| EOF | — | exactly `64 + plen` bytes (one extra byte read must return 0) |

QDATA files are raw `XM6NeuPro` containers: size `== plen`, CRC32 of first
64 bytes `== head_crc` (`0xD77E1A8E`, shared stock header), exact EOF.
The optimized payload CRC is **not** pinned (not derivable from stock EG).

ARM64 files (`Z8L5`/`Z8FA`): magic at +0x00, version at +0x04, total-size
word at +0x0C `== file size`, exact EOF.

## DRAM write gates

- PCNN row applies only if ResMap `loaded == 1` and the DRAM region CRC32
  equals the stock CRC or this module's earlier bytes; otherwise the row is
  left untouched (`RAM not stock (skipped)`).
- QDATA rows use a **patched-form CRC gate**: the DSP loader patches one
  word per segment at `seg_base+0x38` with the segment's DSP-view
  self-address `(uint32_t)VA + 0x40000000` (file value 0; segment bases
  ANI `0x33C0/0x41780/0xC4E00`, VEH `0x3100/0x414C0/0xC4700`). The gate
  accepts either the NOR form or the patched form (job-init patch timing
  varies); after writing, the module re-applies the patch words itself.
- Runtime job-init also mutates tile-field words inside the QDATA data
  sections (observed ANI band `0x2FC70–0x319EF`). A 64-byte sample at
  file offset `0xE0000` (stock ≠ optimized there for both models)
  disambiguates mutated-stock from mutated-optimized; mutated-applied is
  re-baselined instead of failing.
- After every write: cache clean to PoC + full re-CRC. Mismatch restores
  stock bytes from SPI-NOR (then re-patches QDATA seg words) and verifies.
- Native helpers (firmware `memcpy 0x4123D580`, card open/read/close
  `0x402E661C/67EC/667C`) are used only after 16-byte preimage checks.

## Menu controls

| Control | Options | Default | Effect |
|---|---|---|---|
| Detection models | Stock / Optimized | Optimized | Stock restores NOR bytes immediately |
| Bird model | V4 / V3 / V2 / V3 calibrated | V4 | 744 variant |
| Auto models | v2 / v1 / v1 calibrated | v2 | both QDATA detectors together |
| Face refiner | v2 / v1 | v2 | validation target only (inactive) |
| Status + one row per model | — | — | live status text (below) |

Selections persist in `FENESTRA/zfaf.sel` (`opt=`, `bird=`, `auto=`, `face=`).

Status texts: `Optimized`, `Stock`, `No file (stock)`, `Bad file (stock kept)`,
`Not loaded yet`, `RAM not stock (skipped)`, `Card I/O error`,
`Address check failed`, `Verify failed -> stock`, `Restore FAILED`,
`Validated (inactive)` (refiners), `Waiting`. A 2-second watchdog re-applies
any model whose sampled DRAM words revert to stock.

## Package

`zf-afmodels.wlm`, target `zf-c301`, identity
`6891edd22d9a40042e4718480d29082682bbd12aea172c51f4f164b97f74fe08`
(stock EG payload SHA-256 without CRC) — loads only on Zf C3.01 with the
Fenestra link81 core. Current release: **v0.2.0, 23,450 B,
SHA-256 `2f4a7f2e…`** (see `SHA256SUMS.txt` in the release).
