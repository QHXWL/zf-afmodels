# optimized_models

Optimized EXPEED 7 subject-detection weights, mirroring the layout of the
parent repository ([YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)):

```
optimized_models/
├── ipu/        PCNNP700/740/744(V2/V3/V3_CAL/V4)/750(+CAL)/754
├── neupro_s/   QDATA_ANI/VEH (+V2, +CAL), BIRDNP, FACENP(+V2)
└── arm64/      LAND5MDL, FACEMDL_A1A
```

**Weights are not tracked in this git repo** (upstream has no license file;
`.gitignore` blocks `*.BIN`). Get them either way:

1. **Release asset (recommended):** `optimized_models.zip` attached to the
   [v0.2.0 release](https://github.com/QHXWL/zf-afmodels/releases/tag/v0.2.0)
   (SHA-256 `c77c79b2…`). Unzip and copy the files you want next to
   `zf-afmodels.wlm` in the card's `FENESTRA/` folder.
2. **Upstream directly:** clone the parent repo (sparse is enough):
   `git clone --depth 1 --filter=blob:none --sparse https://github.com/YCX81/expeed7-models`
   then `git -C expeed7-models sparse-checkout set optimized_models e7_weights`.

File names on the card must match the module's expected names exactly —
see [../docs/reference-module.md](../docs/reference-module.md).
