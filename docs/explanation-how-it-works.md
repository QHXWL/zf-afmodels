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
              stock CRC gate ───────┘        mismatch ──restore── NOR bytes + seg patches
```

1. **Generated model table.** `tools/generate_payload.py` derives every
   address, offset, size and CRC from the stock EG and refuses to emit on
   anchor mismatch. Nothing is hand-copied from the Z8 (whose loaders,
   ResMap and DRAM pointers all differ — a verbatim port fails).
2. **Whole-file validation before any write.** Card reads land in a staging
   buffer (1.5 MiB, 64 KiB fallback); header fields, payload CRC and exact
   EOF are checked first. The Z8M1 payload is written behind the stock
   PCNNP header, which stays in DRAM untouched.
3. **Writes only over known bytes.** A region is overwritten only if its
   CRC32 equals stock or this module's earlier bytes. Anything else is
   left alone and reported — the module never guesses what unknown memory
   contains.
4. **Verify and restore.** After writing, the region is cache-cleaned and
   re-CRC'd; on mismatch the stock NOR bytes are restored and re-verified.
   The menu's **Stock** choice and module STOP both restore.
5. **Watchdog.** Firmware resume paths can re-copy stock weights from NOR.
   Sampled DRAM words are compared every 2 s; reverted models re-apply.

### The QDATA seg-patch discovery

Hardware testing (2026-12-12) found QDATA rows stuck at `RAM not stock`
while PCNN rows applied fine. Segment-level FXP2 reads showed the DSP
loader patches one word per segment (`seg+0x38`) with the segment's
DSP-view self-address `(uint32_t)VA + 0x40000000` after copying — so the
DRAM copy's CRC never equals the NOR file CRC the module first used as its
gate. Worse, those patch words are written by later job init, so at apply
time the copy may still be in NOR form. The gate now computes the expected
CRC in both forms (substituting the patch words), accepts either, and
re-applies the patches itself after every write/restore.

A second hardware finding: job init also mutates tile-field words inside
the QDATA data sections (observed ANI band `0x2FC70–0x319EF`, values like
`0x60xxxxxx` pointers, regular 0x40 stride). That breaks exact-CRC
verification for legitimately-applied models. The module therefore also
captures a 64-byte discriminating sample (offset `0xE0000`, where stock and
optimized bytes differ for both detectors) during detect and file passes:
mutated-optimized is re-baselined as applied, mutated-stock still triggers
a fresh apply.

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
- **Exact CRC gates vs availability:** strict gates caused the QDATA
  `RAM not stock` failure (loader-patched words). The patched-form and
  sample-based gates are more permissive by exactly the transformations
  firmware itself performs — no wider.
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
