import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('manifest', ROOT/'tools/owner_codegen_manifest.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class OwnerManifestTests(unittest.TestCase):
    def test_distinct_records_include_observed_callback(self):
        paths = [ROOT/'tools/sdk-patches/owner-branch-hints.json', ROOT/'real-runtime/host-validation/runtime-target-hints.json']
        groups = m.read_targets(paths)
        self.assertEqual([len(g[1]) for g in groups], [15, 2])
        self.assertEqual(groups[1][1], ['0x82D7D668', '0x82D7D648'])

    def test_wrong_input_creates_nothing(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); x = root/'input.xex'; x.write_bytes(b'wrong')
            with self.assertRaisesRegex(ValueError, 'digest'):
                m.write_manifest(x, root/'out.toml', [])
            self.assertFalse((root/'out.toml').exists())

    def test_duplicate_unaligned_and_foreign_hints_rejected(self):
        with tempfile.TemporaryDirectory() as t:
            path = Path(t)/'hints.json'
            for digest, targets in [(m.OWNER_SHA256, ['0x82D7D668', '0x82d7d668']),
                                    (m.OWNER_SHA256, ['0x82D7D669']),
                                    ('wrong', ['0x82D7D668'])]:
                path.write_text(json.dumps({'input_sha256': digest, 'hints': [{'target': v} for v in targets]}))
                with self.assertRaises(ValueError):
                    m.read_targets([path])

    def test_never_overwrites_manifest(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); x = root/'input.xex'; x.write_bytes(b'synthetic')
            out = root/'out.toml'; out.write_text('keep')
            with patch.object(m.hashlib, 'sha256') as digest:
                digest.return_value.hexdigest.return_value = m.OWNER_SHA256
                with self.assertRaises(FileExistsError):
                    m.write_manifest(x, out, [])
            self.assertEqual(out.read_text(), 'keep')


if __name__ == '__main__':
    unittest.main()
