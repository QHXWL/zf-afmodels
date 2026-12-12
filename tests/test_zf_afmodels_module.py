"""Host simulation and .wlm build tests for zf-afmodels.wlm.

Inputs (skipped when absent):
  * Fenestra tree   $FENESTRA_LINK81 (default: ../zf-fw/repos/fenestra/Fenestra-link81)
  * stock Zf EG     $ZF_EG (default: ../zf-fw/firmware/qemu-inputs/eg2110_030100.bi)
  * optimized weights $ZF_AFMODELS_WEIGHTS (default: ../zf-fw/repos/re-and-models/expeed7-models/optimized_models, else /tmp/expeed7-models/optimized_models)
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FENESTRA = Path(os.environ.get(
    "FENESTRA_LINK81", ROOT.parent / "zf-fw" / "repos" / "fenestra" / "Fenestra-link81"))
EG = Path(os.environ.get(
    "ZF_EG", ROOT.parent / "zf-fw" / "firmware" / "qemu-inputs" / "eg2110_030100.bi"))


def _weights_default():
    env = os.environ.get("ZF_AFMODELS_WEIGHTS")
    if env:
        return Path(env)
    for cand in (ROOT.parent / "zf-fw" / "repos" / "re-and-models" / "expeed7-models" / "optimized_models",
                 Path("/tmp/expeed7-models/optimized_models")):
        if (cand / "ipu" / "PCNNP700.BIN").is_file():
            return cand
    return Path("/tmp/expeed7-models/optimized_models")


WEIGHTS = _weights_default()
CARD_FILES = {
    'PCNNP700.BIN': 'ipu/PCNNP700.BIN', 'PCNNP740.BIN': 'ipu/PCNNP740.BIN',
    'PCNNP744_V4.BIN': 'ipu/PCNNP744_V4.BIN',
    'PCNNP744_V3.BIN': 'ipu/PCNNP744_V3.BIN', 'PCNNP744_V2.BIN': 'ipu/PCNNP744_V2.BIN',
    'PCNNP744_V3_CAL.BIN': 'ipu/PCNNP744_V3_CAL.BIN',
    'PCNNP750.BIN': 'ipu/PCNNP750.BIN', 'PCNNP754.BIN': 'ipu/PCNNP754.BIN',
    'QDATA_ANI.BIN': 'neupro_s/QDATA_ANI.BIN', 'QDATA_VEH.BIN': 'neupro_s/QDATA_VEH.BIN',
    'QDATA_ANI_V2.BIN': 'neupro_s/QDATA_ANI_V2.BIN', 'QDATA_VEH_V2.BIN': 'neupro_s/QDATA_VEH_V2.BIN',
    'QDATA_ANI_CAL.BIN': 'neupro_s/QDATA_ANI_CAL.BIN', 'QDATA_VEH_CAL.BIN': 'neupro_s/QDATA_VEH_CAL.BIN',
    'BIRDNP.BIN': 'neupro_s/BIRDNP.BIN',
    'FACENP.BIN': 'neupro_s/FACENP.BIN', 'FACENP_V2.BIN': 'neupro_s/FACENP_V2.BIN',
    'LAND5MDL.BIN': 'arm64/LAND5MDL.BIN', 'FACEMDL_A1A.BIN': 'arm64/FACEMDL_A1A.BIN',
}
SCENARIOS = ('apply', 'small', 'bird_v2', 'auto_v1', 'badslot', 'badrefiner', 'qdata_lazy',
             'qdata_mutated', 'stock_toggle', 'watchdog', 'badfile',
             'longfile', 'badqdata', 'nofile', 'unknown', 'notloaded', 'stop', 'mismatch')


def _card(tmp: Path, scenario: str) -> Path:
    card = tmp / f'card-{scenario}'
    card.mkdir()
    for name, rel in CARD_FILES.items():
        shutil.copyfile(WEIGHTS / rel, card / name)
    if scenario == 'badfile':
        p = card / 'PCNNP750.BIN'
        b = bytearray(p.read_bytes()); b[64 + 0x8000] ^= 0x01; p.write_bytes(bytes(b))
    elif scenario == 'longfile':
        with open(card / 'PCNNP750.BIN', 'ab') as f:
            f.write(b'\0')
    elif scenario == 'badqdata':
        p = card / 'QDATA_ANI_V2.BIN'   # default (v2) variant file
        p.write_bytes(p.read_bytes()[:-1])
    elif scenario == 'badrefiner':
        p = card / 'BIRDNP.BIN'
        b = bytearray(p.read_bytes()); b[64] ^= 0x01; p.write_bytes(bytes(b))   # corrupt Z8BN submagic
    elif scenario == 'badslot':
        p = card / 'PCNNP740.BIN'
        b = bytearray(p.read_bytes()); b[8] ^= 0x01; p.write_bytes(bytes(b))
    elif scenario == 'nofile':
        (card / 'PCNNP754.BIN').unlink()
    return card


class ZfAfModelsTest(unittest.TestCase):
    def test_generated_header_is_current(self):
        if not EG.is_file():
            self.skipTest('stock Zf EG unavailable')
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'h.h'
            subprocess.run(['python3', str(ROOT / 'tools/generate_payload.py'),
                            '--eg', str(EG), '--output', str(out)], check=True, capture_output=True)
            self.assertEqual(out.read_text(), (ROOT / 'src/zf_afmodels_payload.h').read_text())

    def test_host_simulation(self):
        cc = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
        if not cc or not EG.is_file() or not (WEIGHTS / 'ipu/PCNNP700.BIN').is_file():
            self.skipTest('compiler, stock EG or optimized weights unavailable')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            exe = tmp / 'harness'
            subprocess.run([cc, '-std=c11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I', str(FENESTRA), '-I', str(FENESTRA / 'include'),
                            '-I', str(ROOT / 'src'),
                            str(ROOT / 'tests/zf_afmodels_harness.c'), '-o', str(exe)], check=True)
            for scenario in SCENARIOS:
                with self.subTest(scenario=scenario):
                    card = _card(tmp, scenario)
                    run = subprocess.run([str(exe), str(EG), str(card), scenario],
                                         capture_output=True, text=True, timeout=300)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                    self.assertIn('PASS ' + scenario, run.stdout)

    def test_wlm_build(self):
        env = dict(os.environ)
        for bdir in (Path('/Users/sager/GitHub/.toolchains/aarch64-unknown-linux-gnu/bin'),
                     Path('/Users/sager/GitHub/.toolchains/binutils-2.42/bin')):
            if bdir.is_dir():
                env['PATH'] = f'{bdir}:{env.get("PATH", "")}'
        if not (shutil.which('clang', path=env['PATH']) and shutil.which('ld.lld', path=env['PATH'])) and \
           not shutil.which('aarch64-linux-gnu-gcc', path=env['PATH']):
            self.skipTest('AArch64 cross-toolchain unavailable')
        # builder requires owned (in-tree) source+output: stage src/ into the Fenestra tree
        staged = FENESTRA / 'modules' / 'zf-afmodels'
        staged.mkdir(parents=True, exist_ok=True)
        for f in ('module.c', 'zf_afmodels_payload.h', 'zf_sel.h'):
            shutil.copyfile(ROOT / 'src' / f, staged / f)
        out = FENESTRA / 'build' / 'test-zf-afmodels-wlm-tmp'
        if out.exists():
            shutil.rmtree(out)
        try:
            subprocess.run(['python3', str(FENESTRA / 'host/build_sdk_module.py'),
                            str(staged / 'module.c'), '--id', 'zf-afmodels',
                            '--target', 'zf-c301', '--optimize', 's', '--output-dir', str(out)],
                           env=env, check=True, timeout=120)
            wlm = (out / 'zf-afmodels.wlm').read_bytes()
            self.assertEqual(wlm[:8], b'FENESTRA')
            self.assertEqual(wlm[24:56].hex(),
                             '6891edd22d9a40042e4718480d29082682bbd12aea172c51f4f164b97f74fe08')
        finally:
            if out.exists():
                shutil.rmtree(out)


if __name__ == '__main__':
    unittest.main()
