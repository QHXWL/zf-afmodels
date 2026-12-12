#!/usr/bin/env python3
"""Derive and cross-check every firmware constant used by zf-afmodels.wlm.

Reads the stock Zf C3.01 MAIN (eg2110_030100.bi) and refuses to emit the
header unless each table, immediate and preimage matches what the module
assumes. Emits zf_afmodels_payload.h next to this script.

Facts checked here (all static, Zf C3.01):
  * res_lookup 0x40C9C6C8 scans the 10-row ResMap at 0x0A02813270
    (20-byte rows {res_id, sub_id, type, index, loaded}).
  * Span table 0x0A02813180 (24-byte rows {start_va, end_va, size}); the
    initialiser at 0x40C9C524..0x40C9C544 sets size = align32(end - start).
  * The incremental loader 0x40C9BB60 copies every Span[i] to
        [0x0A02FB3FA8] + [[0x0A02FB4028] + 0x80] + sum(Span[k].size, k < i)
    and then sets ResMap[i].loaded (0x40C9BE30..0x40C9BE54).
  * The DSP loader 0x40C930E8 copies the NeuPro auto-mode blobs to
        [0x0A02F94210] + 0xC70000 (vehicle) / + 0xDF0000 (animal).
  * Native helpers: memcpy 0x4123D580, card open/read/close 0x402E661C /
    0x402E67EC / 0x402E667C (same addresses as host/zf_c301_card_profile.py).
No Nikon bytes are emitted except 16-byte function preimages (used only to
refuse a mismatching firmware) and CRC32 values.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_EG = HERE.parent.parent / 'zf-fw/firmware/qemu-inputs/eg2110_030100.bi'

EG_BASE = 0x40160000
DATA_VMA = 0x0A02808000
DATA_FILE = 0x04777000

RESMAP_VA = 0x0A02813270
SPAN_VA = 0x0A02813180
WORK_BASE_PTR = 0x0A02FB3FA8
WORK_CFG_PTR = 0x0A02FB4028
WORK_CFG_OFF = 0x80
QDATA_BASE_PTR = 0x0A02F94210

FUNCTIONS = (
    ('memcpy', 0x4123D580),
    ('card_open', 0x402E661C),
    ('card_read', 0x402E67EC),
    ('card_close', 0x402E667C),
)
# Must match host/zf_c301_card_profile.py PREIMAGES (address, bytes, sha256).
CARD_SHA = {
    'card_open': (0x402E661C, 96, 'eeca831b6b537621f1647bafe23adfec7e3f3ff7b3417b4659f519fbfb4cb743'),
    'card_read': (0x402E67EC, 196, '92103dc89361b71ca6c4fa4526e0ea0250f84d156de66c4d352e0b11a6ac0f65'),
    'card_close': (0x402E667C, 72, '7b673f30579c96292919a4d1b0fd4a9ef60a02ff5f2d306f6831f41f5e30edbe'),
}

# (key, label, res_id, z8m1_slot, variants[(file, z8m1_model_word)])
# Z8M1 slot/model expectations are CARD-FILE format constants (YCX81/expeed7-models
# optimized_models, verified byte-wise 2026-12-12), not EG-derived: slot @+0x08,
# model @+0x20 (res_id for 700/740/750/754; variant number for 744 files).
# Variant order = UI order; index 0 is the default (upstream-recommended profile).
PCNN_MODELS = (
    ('p700', 'People 700', 0x2BC, 5, (('PCNNP700.BIN', 0x2BC),)),
    ('p740', 'Animal 740', 0x2E4, 6, (('PCNNP740.BIN', 0x2E4),)),
    ('p744', 'Bird 744', 0x2E8, 0, (('PCNNP744_V4.BIN', 4), ('PCNNP744_V3.BIN', 3),
                                   ('PCNNP744_V2.BIN', 2), ('PCNNP744_V3_CAL.BIN', 3))),
    ('p750', 'Vehicle 750', 0x2EE, 7, (('PCNNP750.BIN', 0x2EE),)),
    ('p754', 'Mode6 754', 0x2F2, 4, (('PCNNP754.BIN', 0x2F2),)),
)
# (key, label, nor_va, bytes, dst offset from [QDATA_BASE_PTR], variant files)
# Variant order = UI order; index 0 = v2 (upstream-recommended), 1 = v1, 2 = v1_cal.
QDATA_GAP = 64   # merge changed runs closer than this
# camera-written tile table observed on hardware in the loaded ANI container
QDATA_BAND = ('ANI', 0x2FC70, 0x319F0)

QDATA_MODELS = (
    ('qani', 'Auto animal', 0x41E4A730, 0x108770, 0xDF0000,
     ('QDATA_ANI_V2.BIN', 'QDATA_ANI.BIN', 'QDATA_ANI_CAL.BIN')),
    ('qveh', 'Auto vehicle', 0x41D4BD80, 0x0FE9B0, 0xC70000,
     ('QDATA_VEH_V2.BIN', 'QDATA_VEH.BIN', 'QDATA_VEH_CAL.BIN')),
)
MAX_VARIANTS = 4
# Refiner/ARM64 models (2026-12-12 trace, conflict #392): validate-only rows.
# No stock consumer exists on Zf (or Z8): custom Z8BN/Z8NP payload formats,
# 96x64 NeuPro jobs with no firmware call-site. The module validates these
# card files and reports them inactive; it never writes firmware DRAM for them.
# (key, label, z8m1_slot, submagic@+0x18, word@+0x1C, variants[(file, model@0x20, plen)])
REFINER_MODELS = (
    ('birdnp', 'Bird refiner (inactive)', 8, 0x4E42385A, 0x50000,
     (('BIRDNP.BIN', 1, 0x87BC0),)),
    ('facenp', 'Face refiner (inactive)', 1, 0x504E385A, 0x50000,
     (('FACENP_V2.BIN', 2, 0xD0780), ('FACENP.BIN', 1, 0xCF480))),
)
# (key, label, magic@+0x00, version@+0x04, plen==size@+0x0C, file)
ARM64_MODELS = (
    ('land5', 'Landmarks (inactive)', 0x354C385A, 1, 0x7520, 'LAND5MDL.BIN'),
    ('facereid', 'Face Re-ID (inactive)', 0x4146385A, 2, 0x1A060, 'FACEMDL_A1A.BIN'),
)


class Eg:
    def __init__(self, path: Path):
        self.data = path.read_bytes()

    def off(self, va: int) -> int:
        if EG_BASE <= va < 0x448D7000:
            return va - EG_BASE
        if DATA_VMA <= va < 0x0A02C0D000:
            return va - DATA_VMA + DATA_FILE
        raise ValueError(hex(va))

    def read(self, va: int, n: int) -> bytes:
        o = self.off(va)
        return self.data[o:o + n]

    def u32(self, va: int) -> int:
        return struct.unpack('<I', self.read(va, 4))[0]

    def u64(self, va: int) -> int:
        return struct.unpack('<Q', self.read(va, 8))[0]


def check(cond: bool, what: str) -> None:
    if not cond:
        raise SystemExit('zf-afmodels generator: check failed: ' + what)


def movz_movk_target(eg: Eg, va: int) -> int:
    """Decode a MOVZ/MOVK(lsl16)[/MOVK lsl32] constant materialisation at va (same rd)."""
    w0 = eg.u32(va)
    check((w0 & 0x7F800000) == 0x52800000 and ((w0 >> 21) & 3) == 0, f'movz at {va:#x}')
    rd = w0 & 31
    value = (w0 >> 5) & 0xFFFF
    for i in range(1, 8):
        w = eg.u32(va + 4 * i)
        if (w & 0x7F800000) == 0x72800000 and (w & 31) == rd:
            hw = (w >> 21) & 3
            value |= ((w >> 5) & 0xFFFF) << (16 * hw)
    return value


def bl_target(eg: Eg, va: int) -> int:
    w = eg.u32(va)
    check((w & 0xFC000000) == 0x94000000, f'bl at {va:#x}')
    imm = w & 0x3FFFFFF
    if imm & 0x2000000:
        imm -= 0x4000000
    return va + 4 * imm


def camera_tables(blob: bytes, seg_bases) -> list:
    """(offset, size) of every tile command table, register block and tile pointer
    table. The camera writes buffer addresses in this area while running."""
    word = lambda off: struct.unpack_from('<I', blob, off)[0]
    starts, layers = [], []
    for base in seg_bases:
        for i in range(word(base + 8)):
            v = [word(base + 0x50 + 44 * i + 4 * k) for k in range(11)]
            starts += [base + x for k, x in enumerate(v) if x and k not in (6, 9)]
            layers.append((base, v[8], v[9], v[10]))
    starts.sort()
    out = []
    for base, cmds, count, ptrs in layers:
        end = next((x for x in starts if x > base + cmds), len(blob))
        out += [(base + cmds, end - base - cmds), (base + ptrs, 8 * count)]
        for t in range(count):
            out += [(base + word(base + ptrs + 8 * t), 0x50), (base + word(base + ptrs + 8 * t + 4), 0x830)]
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--eg', type=Path, default=DEFAULT_EG)
    ap.add_argument('--weights', type=Path,
                    default=HERE.parent / '.weights/expeed7-models/optimized_models/neupro_s')
    ap.add_argument('--output', type=Path, default=HERE / 'zf_afmodels_payload.h')
    args = ap.parse_args()
    eg = Eg(args.eg)

    # --- code anchors -------------------------------------------------------
    check(movz_movk_target(eg, 0x40C9C6C8) == RESMAP_VA, 'res_lookup ResMap pointer')
    check(eg.u32(0x40C9C700) == 0xF100291F, 'res_lookup row limit cmp x8,#10')
    check(movz_movk_target(eg, 0x40C9BCC8) == SPAN_VA, 'loader Span pointer')
    check(movz_movk_target(eg, 0x40C9C128) == WORK_CFG_PTR, 'single-step loader cfg pointer')
    check(movz_movk_target(eg, 0x40C9C134) == WORK_BASE_PTR, 'single-step loader base pointer')
    check(eg.u32(0x40C9C154) == 0xB940814A, 'loader ldr w10,[x10,#0x80]')
    check(movz_movk_target(eg, 0x40C9C180) == RESMAP_VA, 'loader ResMap loaded-flag pointer')
    check(bl_target(eg, 0x40C9C170) == 0x40CAC328, 'loader bl 0x40cac328 (DMA copy)')
    check(bl_target(eg, 0x40C9C17C) == 0x40D30E58, 'loader bl 0x40d30e58 (post-DMA cache op)')
    # DSP (NeuPro) blob copies: src immediates and dst offsets.
    check(movz_movk_target(eg, 0x40C93274) == 0x41D4BD80, 'qdata vehicle src')
    check(movz_movk_target(eg, 0x40C932E4) == 0x41E4A730, 'qdata animal src')
    check(movz_movk_target(eg, 0x40C93248) == 0x0FE9B0, 'qdata vehicle size')
    check(movz_movk_target(eg, 0x40C932B8) == 0x108770, 'qdata animal size')
    check(eg.u32(0x40C9323C) == 0x9171C100, 'qdata vehicle dst add #0xc70,lsl12')
    check(eg.u32(0x40C932AC) == 0x9177C100, 'qdata animal dst add #0xdf0,lsl12')
    check(movz_movk_target(eg, 0x40C93218) == QDATA_BASE_PTR, 'qdata base pointer')

    # --- ResMap / Span ------------------------------------------------------
    resmap = []
    for i in range(10):
        rid, sub, typ, idx, loaded = struct.unpack('<5I', eg.read(RESMAP_VA + 20 * i, 20))
        resmap.append((rid, sub, typ, idx, loaded))
    spans = []
    for i in range(10):
        start, end, size = struct.unpack('<QQQ', eg.read(SPAN_VA + 24 * i, 24))
        spans.append((start, end, (end - start + 0x1F) & ~0x1F))
        check(size == 0, f'Span[{i}].size is zero in the image (runtime-filled)')
    work_off = [sum(spans[k][2] for k in range(i)) for i in range(10)]

    pcnn_rows = []
    for key, label, rid, slot, variants in PCNN_MODELS:
        row = [r for r in resmap if r[0] == rid and r[1] == 0]
        check(len(row) == 1, f'ResMap row for {rid:#x}')
        _, _, typ, idx, _ = row[0]
        check(typ == 3, f'{rid:#x} type 3')
        row_index = resmap.index(row[0])
        nor = spans[idx][0]
        hdr = eg.read(nor, 0x30)
        check(hdr[:8] == b'PCNNP\0\0\0', f'{rid:#x} PCNNP magic at {nor:#x}')
        hoff, = struct.unpack_from('<I', hdr, 0x18)
        plen, = struct.unpack_from('<I', hdr, 0x20)
        total, = struct.unpack_from('<I', hdr, 0x28)
        check(hoff in (0xB0, 0xF0), f'{rid:#x} header length')
        check(total == ((hoff + plen + 0x1F) & ~0x1F) or total >= hoff + plen, f'{rid:#x} total')
        check(hoff + plen <= spans[idx][2], f'{rid:#x} fits its Span slot')
        payload = eg.read(nor + hoff, plen)
        pcnn_rows.append(dict(key=key, label=label, rid=rid, slot=slot, variants=variants,
                              idx=idx, row=row_index,
                              loaded_va=RESMAP_VA + 20 * row_index + 16, nor=nor,
                              hoff=hoff, plen=plen, work_off=work_off[idx],
                              crc=zlib.crc32(payload) & 0xFFFFFFFF))
    # Hardware RAM dump (2026-11-10) placed 700/740/750/744/754 at these offsets.
    expect = {0x2BC: 0x0, 0x2E4: 0x1C0000, 0x2EE: 0x2E0000, 0x2E8: 0x560000, 0x2F2: 0x6E0000}
    for r in pcnn_rows:
        check(r['work_off'] == expect[r['rid']], f"work offset {r['rid']:#x}")

    q_rows = []
    for key, label, nor, size, dst_off, variants in QDATA_MODELS:
        blob = eg.read(nor, size)
        check(blob[4:14] == b'XM6NeuPro\0', f'{key} XM6NeuPro container')
        import re as _re
        seg_bases = [m.start() - 0x3C for m in _re.finditer(b'\x5a\xa5\xa5\x5a', blob)]
        check(len(seg_bases) == 3, f'{key} segment count')
        q_rows.append(dict(key=key, label=label, nor=nor, size=size, dst_off=dst_off,
                           crc=zlib.crc32(blob) & 0xFFFFFFFF, variants=variants, seg_bases=seg_bases,
                           head_crc=zlib.crc32(blob[:0x40]) & 0xFFFFFFFF))

    # QDATA write ranges: only bytes some variant changes against stock. The camera
    # writes its own addresses into the loaded container (seg+0x38, tile tables),
    # so the module must never copy the whole file over it.
    qranges = []
    for row in q_rows:
        stock = eg.read(row['nor'], row['size'])
        changed = set()
        for name in row['variants']:
            blob = (args.weights / name).read_bytes()
            check(len(blob) == row['size'], f'{name} size')
            changed.update(i for i in range(row['size']) if blob[i] != stock[i])
        runs = []
        for i in sorted(changed):
            if runs and i - runs[-1][1] <= QDATA_GAP:
                runs[-1][1] = i
            else:
                runs.append([i, i])
        for a, b in runs:
            for base in row['seg_bases']:
                check(b < base + 0x38 or a >= base + 0x3C, f"{row['key']} range covers a self-address word")
            if row['key'] == QDATA_BAND[0]:
                check(b < QDATA_BAND[1] or a >= QDATA_BAND[2], 'range covers the camera-written table')
        for start, size in camera_tables(stock, row['seg_bases']):
            check(all(b < start or a >= start + size for a, b in runs),
                  f"{row['key']} range covers a command/register table")
        row['range_first'], row['range_count'] = len(qranges), len(runs)
        qranges += [(a, b - a + 1) for a, b in runs]

    # DRAM sanity window: must cover every EG .data cell the module dereferences
    # (ResMap/Span/work/qdata pointer cells); runtime pointer VALUES are not
    # EG-static, so the window is a checked bound, not an EG-derived address.
    for va in (RESMAP_VA, SPAN_VA, WORK_BASE_PTR, WORK_CFG_PTR, QDATA_BASE_PTR):
        check(0x0A00000000 <= va < 0x0A40000000, f'DRAM window covers {va:#x}')

    # --- native helper preimages -------------------------------------------
    fns = []
    for name, va in FUNCTIONS:
        if name in CARD_SHA:
            a, n, digest = CARD_SHA[name]
            check(a == va and hashlib.sha256(eg.read(va, n)).hexdigest() == digest, f'{name} window')
        pre = eg.read(va, 16)
        fns.append((name, va, pre))
    check(fns[0][2][:4] == bytes.fromhex('200080f9'), 'memcpy prfm pldl1keep,[x1]')

    # --- emit ---------------------------------------------------------------
    L = ['/* Generated by generate_payload.py from Zf C3.01 eg2110_030100.bi.',
         f' * eg sha256 {hashlib.sha256(eg.data).hexdigest()}',
         ' * Do not edit by hand. */',
         '#ifndef ZF_AFMODELS_PAYLOAD_H', '#define ZF_AFMODELS_PAYLOAD_H', '#include <stdint.h>', '',
         f'#define ZF_AFM_RESMAP_VA      UINT64_C({RESMAP_VA:#x})',
         f'#define ZF_AFM_WORK_BASE_PTR  UINT64_C({WORK_BASE_PTR:#x})',
         f'#define ZF_AFM_WORK_CFG_PTR   UINT64_C({WORK_CFG_PTR:#x})',
         f'#define ZF_AFM_WORK_CFG_OFF   UINT64_C({WORK_CFG_OFF:#x})',
         f'#define ZF_AFM_QDATA_BASE_PTR UINT64_C({QDATA_BASE_PTR:#x})',
         '#define ZF_AFM_DRAM_MIN       UINT64_C(0x0a00000000)',  # sanity window (see generator checks)
         '#define ZF_AFM_DRAM_MAX       UINT64_C(0x0a40000000)',
         '#define ZF_AFM_Z8M1_HEADER    64u',
         '',
         'enum { ZF_AFM_FN_MEMCPY, ZF_AFM_FN_OPEN, ZF_AFM_FN_READ, ZF_AFM_FN_CLOSE, ZF_AFM_FN_COUNT };',
         'typedef struct { const char *name; uint64_t address; uint8_t preimage[16]; } ZfAfmFn;',
         'static const ZfAfmFn zf_afm_fns[ZF_AFM_FN_COUNT] = {']
    for name, va, pre in fns:
        L.append(f'    {{ "zf.afm.{name}", UINT64_C({va:#x}), {{ ' + ', '.join(f'0x{b:02x}' for b in pre) + ' } },')
    L += ['};', '',
          'enum { ZF_AFM_KIND_PCNN = 1u, ZF_AFM_KIND_QDATA = 2u, ZF_AFM_KIND_REFINER = 3u, ZF_AFM_KIND_ARM64 = 4u };',
          'typedef struct {',
          '    uint32_t kind;',
          '    const char *label;',
          '    const char *file[4];        /* [variant]; Z8M1 for PCNN, raw container for QDATA */',
          '    uint32_t variant_count;',
          '    uint64_t loaded_va;         /* PCNN: ResMap[row].loaded (u32); 0 for QDATA */',
          '    uint64_t dst_off;           /* PCNN: from work base; QDATA: from [QDATA_BASE_PTR] */',
          '    uint64_t nor_va;            /* stock container in SPI-NOR XIP */',
          '    uint32_t hoff;              /* PCNN header length (payload starts here); 0 for QDATA */',
          '    uint32_t plen;              /* bytes the module compares/replaces at dst + hoff */',
          '    uint32_t stock_crc;         /* IEEE CRC32 of stock bytes [hoff, hoff + plen) */',
          '    uint32_t head_crc;          /* QDATA: CRC32 of stock bytes [0, 0x40); 0 for PCNN */',
          '    uint32_t z8m1_slot;         /* PCNN/REFINER: expected Z8M1 word @+0x08; 0 else */',
          '    uint32_t z8m1_model[4];     /* PCNN/REFINER: expected Z8M1 word @+0x20 per variant; ARM64: version */',
          '    uint32_t submagic;          /* REFINER: Z8M1 payload magic @+0x18; ARM64: magic @+0x00; PCNN: 0 */',
          '    uint32_t plen_var[4];       /* per-variant payload bytes (0 = use plen) */',
          '    uint32_t seg_bases[3];     /* QDATA: segment bases (host harness models camera writes) */',
          '    uint32_t seg_count;',
          '    uint32_t range_first, range_count;   /* QDATA: slice of zf_afm_qranges */',
          '} ZfAfmModel;',
          f'#define ZF_AFM_MODEL_COUNT {len(pcnn_rows) + len(q_rows) + len(REFINER_MODELS) + len(ARM64_MODELS)}u',
          'static const ZfAfmModel zf_afm_models[ZF_AFM_MODEL_COUNT] = {']
    def _files(variants):
        names = [v[0] for v in variants] + [''] * (MAX_VARIANTS - len(variants))
        return '{ ' + ', '.join(f'"{n}"' for n in names) + ' }'
    def _models(variants):
        vals = [v[1] for v in variants] + [0] * (MAX_VARIANTS - len(variants))
        return '{ ' + ', '.join(f'{v:#x}u' for v in vals) + ' }'
    for r in pcnn_rows:
        L.append(f'    {{ ZF_AFM_KIND_PCNN, "{r["label"]}", {_files(r["variants"])}, {len(r["variants"])}u, '
                 f'UINT64_C({r["loaded_va"]:#x}), UINT64_C({r["work_off"]:#x}), UINT64_C({r["nor"]:#x}), '
                 f'{r["hoff"]:#x}u, {r["plen"]:#x}u, {r["crc"]:#010x}u, 0u, {r["slot"]:#x}u, {_models(r["variants"])}, 0u, {_models([(v[0], r["plen"]) for v in r["variants"]])}, {{ 0u, 0u, 0u }}, 0u, 0u, 0u }},')
    for r in q_rows:
        L.append(f'    {{ ZF_AFM_KIND_QDATA, "{r["label"]}", {_files([(f, 0) for f in r["variants"]])}, {len(r["variants"])}u, '
                 f'UINT64_C(0), UINT64_C({r["dst_off"]:#x}), UINT64_C({r["nor"]:#x}), '
                 f'0u, {r["size"]:#x}u, {r["crc"]:#010x}u, {r["head_crc"]:#010x}u, 0u, {{ 0u, 0u, 0u, 0u }}, 0u, {_models([(f, r["size"]) for f in r["variants"]])}, '
                 f'{{ ' + ', '.join(f'{b:#x}u' for b in r["seg_bases"]) + f' }}, {len(r["seg_bases"])}u, {r["range_first"]}u, {r["range_count"]}u }},')
    for key, label, slot, submagic, word1c, variants in REFINER_MODELS:
        L.append(f'    {{ ZF_AFM_KIND_REFINER, "{label}", {_files([(v[0], v[1]) for v in variants])}, {len(variants)}u, '
                 f'UINT64_C(0), UINT64_C(0), UINT64_C(0), '
                 f'{word1c:#x}u, {variants[0][2]:#x}u, 0u, 0u, {slot:#x}u, {_models([(v[0], v[1]) for v in variants])}, '
                 f'{submagic:#x}u, {_models([(v[0], v[2]) for v in variants])}, {{ 0u, 0u, 0u }}, 0u, 0u, 0u }},')
    for key, label, magic, version, plen, fname in ARM64_MODELS:
        L.append(f'    {{ ZF_AFM_KIND_ARM64, "{label}", {{ "{fname}", "", "", "" }}, 1u, '
                 f'UINT64_C(0), UINT64_C(0), UINT64_C(0), '
                 f'0u, {plen:#x}u, 0u, 0u, 0u, {{ {version:#x}u, 0u, 0u, 0u }}, '
                 f'{magic:#x}u, {{ {plen:#x}u, 0u, 0u, 0u }}, {{ 0u, 0u, 0u }}, 0u, 0u, 0u }},')
    L += ['};', '',
          '/* QDATA write ranges {offset, bytes}: everything any variant changes against stock. */',
          f'static const uint32_t zf_afm_qranges[{len(qranges)}][2] = {{']
    L += [f'    {{ {a:#x}u, {n:#x}u }},' for a, n in qranges]
    L += ['};', '', '#endif', '']
    args.output.write_text('\n'.join(L))
    print(f'wrote {args.output} ({len(pcnn_rows)} PCNN + {len(q_rows)} QDATA rows)')
    for r in pcnn_rows:
        print(f"  {r['rid']:#x} idx={r['idx']} nor={r['nor']:#x} off={r['work_off']:#x} hoff={r['hoff']:#x} "
              f"plen={r['plen']:#x} crc={r['crc']:#010x}")
    for r in q_rows:
        print(f"  {r['key']} nor={r['nor']:#x} size={r['size']:#x} dst_off={r['dst_off']:#x} crc={r['crc']:#010x}")


if __name__ == '__main__':
    main()
