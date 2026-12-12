# Load optimized AF subject models on your Nikon Zf

You'll put the `zf-afmodels` Fenestra module and the optimized EXPEED 7
detector weights onto an SD card, boot the camera, and confirm the module
menu reports the optimized models active. Takes about five minutes.

## What you'll need

- Nikon Zf with firmware **C 3.01** and the Fenestra (link81) core installed
- An exFAT SD card with a `FENESTRA` folder
- This repo's release `.wlm` (or a local build — see the
  [How-to](howto-build-test-stage.md))
- Optimized weights from the fork:
  [QHXWL/expeed7-models](https://github.com/QHXWL/expeed7-models)
  (`optimized_models/` tree; upstream parent:
  [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models))

## Step 1: Copy the module and weights to the card

```sh
C="/Volumes/<card>/FENESTRA"
W=path/to/expeed7-models/optimized_models

cp -X build/zf-afmodels-wlm/zf-afmodels.wlm "$C/"
for f in PCNNP700 PCNNP740 PCNNP744_V4 PCNNP750 PCNNP754; do
  cp -X "$W/ipu/$f.BIN" "$C/"
done
cp -X "$W/neupro_s/QDATA_ANI_V2.BIN" "$W/neupro_s/QDATA_VEH_V2.BIN" "$C/"
find "$C" -name '._*' -delete   # remove macOS AppleDouble files
sync
```

You now have the five PCNN detectors (Bird defaults to V4) and both NeuPro
Auto detectors (defaults to v2) on the card. Optional files (other Bird
variants, calibrated profiles, refiners) are listed in the
[Reference](reference-module.md) — leave any out and that row simply stays
stock.

## Step 2: Boot the camera and open the module page

Insert the card, power the camera on (modules load at boot), and open
**Fenestra → AF Subject Models**.

Give it a few seconds: the module validates each card file, writes the
optimized payloads into the DRAM copies the firmware already loaded, then
verifies every region by CRC.

## Step 3: Confirm you see Optimized 7/11

The Status row should read:

```
Optimized 7/11, 4 staged inactive
```

- The five PCNN rows and both Auto rows read **Optimized**
- The four refiner rows (Bird/Face refiners, Landmarks, Face Re-ID) read
  **Validated (inactive)** if their files are present — that's expected:
  stock firmware has no consumer for them yet, so the module validates
  them without applying anything (see [Explanation](explanation-how-it-works.md))

Pick a Bird variant if you prefer V3 (low false-positive) or V2 (high
recall) over the V4 default; the choice persists in `FENESTRA/zfaf.sel`.
Set **Detection models → Stock** at any time to restore the original
weariness bytes immediately.

## What you built

Your Zf now runs the optimized EXPEED 7 subject detectors from DRAM copies
— stock firmware bytes are untouched, and removing the card (or choosing
Stock) restores stock behaviour. Next steps: read the
[Reference](reference-module.md) for every model/variant and status text,
or the [Explanation](explanation-how-it-works.md) for how the QDATA
segment-patch and runtime-mutation handling works under the hood.
