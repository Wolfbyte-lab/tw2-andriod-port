"""Codegen safety checks use synthetic data, never a real guest executable."""
import contextlib
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch, Mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('recomp_safety', ROOT/'tools/recomp_xex.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

@contextlib.contextmanager
def workdir(path):
    old = os.getcwd()
    try:
        os.chdir(path)
        yield
    finally:
        os.chdir(old)

class CodegenSafetyTests(unittest.TestCase):
    def test_exact_upstream_hash_required(self):
        module.require_supported_input(module.SUPPORTED_XEX_SHA256)
        with self.assertRaisesRegex(ValueError, 'Refusing to reuse'):
            module.require_supported_input('7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0')

    def test_unknown_input_creates_no_output_or_patched_config(self):
        with tempfile.TemporaryDirectory() as tmp, workdir(tmp):
            Path('game_bin').mkdir()
            Path('game_bin/default.xex').write_bytes(b'synthetic unknown build')
            with self.assertRaisesRegex(ValueError, 'Unverified XEX'):
                module.main()
            self.assertFalse(Path('generated_src').exists())
            self.assertFalse(Path('tools/recomp_stage').exists())

    def test_null_registry_does_not_claim_active_codegen(self):
        with tempfile.TemporaryDirectory() as tmp, workdir(tmp):
            Path('game_bin').mkdir()
            Path('game_bin/default.xex').write_bytes(b'synthetic test only')
            digest = Mock()
            digest.hexdigest.return_value = module.SUPPORTED_XEX_SHA256
            with patch.object(module.hashlib, 'sha256', return_value=digest), \
                 patch.object(module, 'find_rexglue_binary', return_value=''), \
                 patch.object(module, 'extract_pdata_functions_from_xex', return_value=[]):
                module.main()
            result = Path('generated_src/tw2_recomp_init.cpp').read_text()
            self.assertIn('TW2_IsDirectCodegenActive() { return false; }', result)
            self.assertIn('return nullptr;', result)

if __name__ == '__main__':
    unittest.main()
