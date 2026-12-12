# optimized_models

Optimized EXPEED 7 subject-detection weights, mirroring the layout of the
parent repository ([YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)):

```
optimized_models/
├── ipu/        PCNNP700/740/744(V2/V3/V3_CAL/V4)/750(+CAL)/754
├── neupro_s/   QDATA_ANI/VEH (+V2, +CAL), BIRDNP, FACENP(+V2)
└── arm64/      LAND5MDL, FACEMDL_A1A
```

**Weights are not tracked in this repo or attached to its releases** (the parent
has no license file; `.gitignore` blocks `*.BIN`). `./install.sh` downloads them
from the parent into `.weights/expeed7-models/optimized_models/` and verifies
their checksums.

File names on the card must match the module's expected names exactly —
see [../docs/reference-module.md](../docs/reference-module.md).
