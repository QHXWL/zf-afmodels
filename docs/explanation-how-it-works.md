# How zf-afmodels works, and why

The module swaps EXPEED 7 subject-detection weights without touching
firmware bytes: Nikon already copies every network from SPI-NOR into DRAM
at boot, so the module simply overwrites those DRAM copies with optimized
weights supplied on the SD card.

## The problem

Subject-detection networks (PCNNP700–754, NeuPro QDATA) live inside the
encrypted stock firmware image. Users who want improved detectors (the
YCX81 optimized weights: better small-target recall, fewer false positives)
cannot reflash modified firmware easily, and the upstream optimized PCNNP
files use a custom 64-byte `Z8M1` wrapper that stock firmware cannot load
directly. A loader has to bridge three mismatches: file format (Z8M1
wrapper vs stock PCNNP container), location (card vs DRAM copies), and
safety (never write over memory whose provenance is unknown).

## The approach

```
card file (Z8M1) ──validate──▶ staging buffer ──memcpy──▶ DRAM work copy ──clean+CRC──▶ verified
                                    ▲                              │
              stock CRC gate ───────┘        mismatch ──restore── NOR bytes
```

1. **Generated model table.** `tools/generate_payload.py` derives every
   address, offset, size and CRC from the stock EG and refuses to emit on
   anchor mismatch. Nothing is hand-copied from the Z8 (whose loaders,
   ResMap and DRAM pointers all differ — a verbatim port fails).
2. **Whole-file validation before any write.** Card reads land in a staging
   buffer (1.5 MiB, no fallback); header fields, payload CRC and exact
   EOF are checked first. The Z8M1 payload is written behind the stock
   PCNNP header, which stays in DRAM untouched.
3. **Writes only over known bytes.** An area is overwritten only if its
   CRC32 equals stock or this module's earlier bytes. Anything else is
   left alone and reported.
4. **Verify and restore.** After writing, the region is cache-cleaned and
   re-CRC'd; on mismatch the stock NOR bytes are restored and re-verified.
   The menu's **Stock** choice restores. Module STOP (power-off) writes nothing,
   because the weights live in DRAM and the power-off wait is short.
5. **Watchdog.** Firmware resume paths can re-copy stock weights from NOR.
   Sampled words inside the written areas are compared every 2 s; reverted
   models re-apply.

### How Auto subject detection uses the models

Auto does not use one of the `PCNN` networks to find animals and vehicles. It
runs two NeuPro-S networks, animal and vehicle, from the two `QDATA` containers.

1. At start-up the DSP loader (`0x40C930E8`) copies each container from
   SPI-NOR into the DSP area: vehicle at `[0x0A02F94210] + 0xC70000`, animal
   at `+ 0xDF0000`.
2. A container holds three segments. Each has, per layer, weights, bias,
   output limits, shift and multiplier arrays, and a list of *tile commands*:
   what the engine executes for one patch of the frame.
3. While running, the camera writes into that same copy: each segment's own
   address at `seg+0x38`, and working-buffer addresses (values like
   `0x6023D600`) into the tile commands. Read from a Zf over USB.
4. The engine works from this copy. That it re-reads the weights for every
   frame is inferred from their size (about 1 MiB a network); it has not been
   measured.

So a loaded container is partly Nikon's data and partly the camera's live
state. An earlier build copied the whole card file over it, which zeroed those
addresses. That is the likely cause of the lagging subject box and lock-up
seen on camera with that build; with the current design it stays smooth.

### How new weights are inserted

Only the byte ranges that some shipped variant changes against stock are
touched: 34 ranges in the generated table, all weights, bias and limits, none
overlapping a command table, register block or pointer table. Reading, writing,
CRC checks, restore and the watchdog all use those ranges and nothing else.
`PCNN` payloads are changed only in weight and bias data too, and the camera
does not write into them, so they are copied whole.

To use new weights:

1. Keep the stock container's size and layout. Change only weight, bias and
   limit values.
2. Name the files `QDATA_ANI_V2.BIN` and `QDATA_VEH_V2.BIN` (or the v1 /
   calibrated names) and put them in `FENESTRA/`.
3. In the menu set **Detection models** to `Optimized` and pick **Auto models**.

If your weights change bytes outside the current ranges, those bytes are not
copied. Put the files in a directory and regenerate the table, which also
refuses any range that would cover a command table:

```sh
python3 tools/generate_payload.py --eg eg2110_030100.bi \
    --weights path/to/neupro_s --output src/zf_afmodels_payload.h
```

### Why refiners are validate-only

`BIRDNP`/`FACENP` are NeuPro-S 96×64 second-stage refiners in custom
`Z8BN`/`Z8NP` containers — not stock `XM6NeuPro` format (no graph section,
no markers; even upstream's host CDNN parser cannot consume them, and no
runner is published). Stock firmware has no call-site that loads a NeuPro
refiner after PCNN detection (its stage-2 is the IPU PCNNP710/720 at
32×32), on Zf **or** Z8. Loading refiner bytes into a dormant span slot
would change nothing. The module therefore validates refiner card files
(format, CRCs, EOF) and reports `Validated (inactive)` — an honest status
instead of a fake effect. A functional port needs a custom-format job
loader, a 96×64 crop stage, and a cave call-site at the 710/720 setup
functions; see the zf-fw research trace.

## Trade-offs

- **DRAM overwrite vs firmware patch:** zero reflash risk and instant
  Stock revert, at the cost of re-applying every boot and a brief
  mixed-weight window while a ~1.5 MB copy lands (a detection frame
  running mid-copy can see half-old/half-new weights for one frame). No
  quiescence gate exists in stock firmware to wait for; the copy takes
  milliseconds.
- **What the CRC covers:** for `QDATA` it covers the written ranges only,
  because the rest of the container changes while the camera runs. A wrong
  base address would still fail the check, as over 900 KiB must match.
- **QDATA payload CRC not pinned:** the optimized payload CRC cannot be
  derived from the stock EG, so QDATA files are checked by size, head-64
  CRC and EOF only. A same-size file with a stock header but wrong weights
  would be applied after the DRAM gate. Accepted because the alternative
  (pinning upstream CRCs) breaks on any upstream re-export.
- **No hooks:** link81's `core.hooks` cannot install, so the module uses
  only declared native bindings with preimage checks plus `core.machine`
  accesses. That limits it to data-plane swaps — no new firmware behaviour
  (which is exactly why refiners cannot be made functional yet).

## Alternatives considered

- **EG patch (firmware-native):** bake optimized containers into a custom
  firmware image. Rejected for this module: reflash risk, unsigned-package
  admission hurdles, and loss of instant Stock revert. (The merge8 compose
  lineage in zf-fw is the place for that approach.)
- **Loading Z8M1 files directly:** stock loaders expect stock PCNNP/
  `XM6NeuPro` containers; Z8M1 payloads must be unwrapped and written
  behind stock headers (PCNN) or as raw containers (QDATA) — which is what
  the module does.
- **Waiting for upstream loader:** YCX81's Fenestra-Z8 tree is
  emulation-only and contains no AF-weights loader; this module is the
  first/only camera loader for these files.
