from pathlib import Path
import tempfile
import importlib.util
import unittest
SPEC=importlib.util.spec_from_file_location('audit_import_stubs',Path(__file__).resolve().parents[1]/'real-runtime/audit_import_stubs.py')
MOD=importlib.util.module_from_spec(SPEC);SPEC.loader.exec_module(MOD)
class StubAudit(unittest.TestCase):
    def test_counts_and_keeps_unknowns(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);gen=root/'gen';sdk=root/'sdk';gen.mkdir();(sdk/'src').mkdir(parents=True)
            (gen/'synthetic_recomp.0.cpp').write_text('__imp__Alpha(ctx, base);\n__imp__Alpha(ctx, base);\n__imp__Beta(ctx, base);\n__imp__Gamma(ctx, base);\n__imp__Delta(ctx, base);')
            (sdk/'src/exports.cpp').write_text('REX_EXPORT_STUB(__imp__Alpha);\nREX_EXPORT(__imp__Beta, entry)\nREX_EXPORT_STUB_RETURN(__imp__Delta, 0);')
            result=MOD.audit(gen,sdk)
            self.assertEqual(result['distinct_generated_direct_imports'],4)
            self.assertEqual(result['explicit_stub_exports'][0]['generated_call_sites'],2)
            self.assertEqual([x['name'] for x in result['explicit_stub_exports']],['__imp__Alpha','__imp__Delta'])
            self.assertEqual(result['unclassified_imports'],['__imp__Gamma'])
            self.assertFalse(result['game_executed'])
if __name__=='__main__':unittest.main()
