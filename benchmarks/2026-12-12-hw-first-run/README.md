# Hardware verification — 2026-12-12 (first camera run)

JSON reports are read-only Fenestra USB Debug (FXP2) probe outputs
(module status is not exposed over FXP2; session token/serial omitted).

| Probe | What it shows |
|---|---|
| `2026-12-12-afmodels1.json` | Identity + ResMap loaded flags; PCNN heads already optimized; QDATA still stock (pre-fix) |
| `2026-12-12-afmodels2.json` | Deeper PCNN windows optimized; QDATA stock (pre-fix build) |
| `2026-12-12-afmodels4.json` | Post-fix: VEH byte-identical to optimized+patched (0 diffs); ANI seg words patched, 478 runtime-mutated bytes in tile band `0x2FC70-0x319EF` |

Menu confirmation (user-reported, same day): `Optimized 7/11, 4 staged
inactive` — Auto animal/vehicle flipped from `RAM not stock` to
`Optimized` after the seg-patch fix. Root causes are documented in
[../docs/explanation-how-it-works.md](../docs/explanation-how-it-works.md).
