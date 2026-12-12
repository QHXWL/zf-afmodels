# Notice

zf-afmodels — Copyright (C) 2026 QHXWL.

Licensed under Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International
(CC BY-NC-SA 4.0, unmodified text in `LICENSE`), with the additional commercial photography
permission in `EXCEPTIONS.md`, which the licensor applies to this project.

This module is built against the Fenestra SDK headers (WonderLantern/Fenestra, CC BY-NC-SA 4.0
with the same permission). Those headers are not included here; they keep their own license and
attribution. The module's state machine follows the pattern of the Fenestra Zf C 3.01 modules.

Weights are **not** tracked in this repository's git history. The optimized model files come from
the parent repository YCX81/expeed7-models, which has no license file. They are not
attached to releases; `install.sh` downloads them from the parent repository onto the
user's machine. No rights to Nikon firmware, trademarks, or third-party materials are
granted. The project is not affiliated with or endorsed by Nikon, YCX81, or the Fenestra
authors, and none of them have reviewed this module.

The repository contains no Nikon firmware, decrypted or modified firmware images, extracted
firmware modules, model weights, or vendor resources. The generated
`src/zf_afmodels_payload.h` contains only addresses, sizes and CRC32 values derived from
the stock Zf C3.01 image, plus 16-byte native-helper preimages used to refuse a mismatching
firmware. Users supply their own camera, firmware and weights.

The software is provided without warranty, as stated in `LICENSE`. Firmware modules
can cause data loss, card corruption, or camera malfunction; a successful test on one camera
is not a guarantee of safe operation on every camera.
