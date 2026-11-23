"""Probe behavior without invoking ReXGlue or loading any guest code."""
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch, Mock

ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('probe', ROOT/'tools/probe_xex_profile.py')
probe=importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)

class ProfileProbeTests(unittest.TestCase):
    def test_manifest_never_imports_another_version_map(self):
        result=probe.manifest_text(Path('/private/game/default.xex'))
        self.assertNotIn('includes', result)
        self.assertNotIn('functions.toml', result)
        self.assertIn('sdk_version = "0.10.0"', result)

    def test_wrong_input_rejected_before_process(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); xex=root/'input.xex'; xex.write_bytes(b'synthetic')
            with patch.object(probe.subprocess, 'check_output') as version:
                with self.assertRaisesRegex(ValueError, 'digest'):
                    probe.run_probe(root/'rexglue', xex, root/'out', 1)
                version.assert_not_called()
            self.assertFalse((root/'out').exists())

    def test_timeout_is_not_codegen_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); xex=root/'input.xex'; xex.write_bytes(b'synthetic')
            digest=Mock(); digest.hexdigest.return_value=probe.OWNER_INPUT_SHA256
            with patch.object(probe.hashlib,'sha256',return_value=digest), \
                 patch.object(probe.subprocess,'check_output',return_value='0.10.0\n'), \
                 patch.object(probe.subprocess,'run',side_effect=subprocess.TimeoutExpired('probe',1)):
                summary=probe.run_probe(root/'rexglue',xex,root/'out',1)
            self.assertTrue(summary['timed_out'])
            self.assertFalse(summary['codegen_completed'])
            self.assertFalse(summary['game_executed'])
            self.assertTrue((root/'out/summary.json').exists())

if __name__=='__main__': unittest.main()
