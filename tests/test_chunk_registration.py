import importlib.util
from pathlib import Path
import tempfile
import unittest

path = Path(__file__).resolve().parents[1] / 'tools/chunk_registration.py'
spec = importlib.util.spec_from_file_location('chunk_registration', path)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class ChunkTests(unittest.TestCase):
    def test_preserves_order_across_boundaries(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source = root / 'register.cpp'
            source.write_text(''.join('  registrar->SetFunction(0x%X, f%d);\n' % (4096 + i*4, i) for i in range(5)))
            result = module.split(source, root/'chunks', 'test', 2)
            self.assertEqual(result, {'pairs':5, 'chunks':3, 'exact_sequence_verified':True})
            self.assertIn('f4', (root/'chunks/test_register_chunk_2.cpp').read_text())
            self.assertNotIn('f4', (root/'chunks/test_register_chunk_1.cpp').read_text())

    def test_rejects_unknown_call_syntax(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source = root/'r.cpp'
            source.write_text('  registrar->SetFunction(address_expression, fn);')
            with self.assertRaises(ValueError): module.split(source, root/'out', 'test')

    def test_rejects_invalid_identifier(self):
        with self.assertRaises(ValueError): module.split(Path('unused'), Path('unused'), 'bad-project')
