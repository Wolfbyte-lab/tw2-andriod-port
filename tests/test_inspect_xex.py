"""Synthetic headers only. Never reads a real game file."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('inspect_xex', ROOT/'tools/inspect_xex.py')
module=importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

class InspectorTests(unittest.TestCase):
    def inspect_bytes(self, data):
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'default.xex'
            path.write_bytes(data)
            return module.inspect(path)

    def header(self):
        data=bytearray(64)
        data[:4]=b'XEX2'
        struct.pack_into('>I',data,20,1)
        struct.pack_into('>II',data,24,0x40006,40)
        struct.pack_into('>IIII',data,40,0x414AAB82,4,4,0x4E4D0855)
        data[58:60]=bytes([1,2])
        return data

    def test_execution_fields_and_hash(self):
        data=self.header()
        result=self.inspect_bytes(data)
        self.assertEqual(result['title_id'],'4E4D0855')
        self.assertEqual(result['media_id'],'414AAB82')
        self.assertEqual(result['version_raw'],'00000004')
        self.assertEqual((result['disc_number'],result['disc_count']),(1,2))
        self.assertEqual(result['sha256'],hashlib.sha256(data).hexdigest())
        self.assertIsNone(result['known_exact_match'])

    def test_bad_magic(self):
        with self.assertRaises(ValueError): self.inspect_bytes(b'not xex'+bytes(30))

    def test_short_fixed_header(self):
        with self.assertRaises(ValueError): self.inspect_bytes(b'XEX2'+bytes(19))

    def test_truncated_optional_table(self):
        data=self.header(); struct.pack_into('>I',data,20,100)
        with self.assertRaises(ValueError): self.inspect_bytes(data)

    def test_truncated_execution_payload(self):
        data=self.header(); struct.pack_into('>I',data,28,60)
        with self.assertRaises(ValueError): self.inspect_bytes(data)

    def test_header_without_execution_info(self):
        data=self.header(); struct.pack_into('>I',data,20,0)
        self.assertNotIn('media_id',self.inspect_bytes(data))

    def test_matching_title_does_not_imply_matching_game_build(self):
        result=self.inspect_bytes(self.header())
        self.assertIsNone(result['known_exact_match'])

if __name__=='__main__': unittest.main()
