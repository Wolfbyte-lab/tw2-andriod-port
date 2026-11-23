"""Synthetic XEX/PE data tests, no real game content."""
import importlib.util
from pathlib import Path
import struct
import unittest

ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('recomp_xex', ROOT/'tools/recomp_xex.py')
module=importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

def fixture():
    pe=bytearray(0x300)
    pe[:2]=b'MZ'
    struct.pack_into('<I',pe,0x3c,0x80)
    pe[0x80:0x84]=b'PE\0\0'
    struct.pack_into('<H',pe,0x86,1)
    struct.pack_into('<H',pe,0x94,0)
    section=0x98
    pe[section:section+8]=b'.pdata\0\0'
    # Raw offset intentionally differs from virtual address.
    struct.pack_into('<IIII',pe,section+8,16,0x1000,16,0x200)
    struct.pack_into('>IIII',pe,0x200,0x82000100,0,0x82000120,0)
    xex=bytearray(0x100)+pe
    xex[:4]=b'XEX2'
    struct.pack_into('>I',xex,8,0x100)
    struct.pack_into('>I',xex,16,0x60)
    struct.pack_into('>I',xex,20,2)
    struct.pack_into('>IIII',xex,24,0x10201,0x82000000,0x3ff,0x80)
    struct.pack_into('>I',xex,0x64,len(pe))
    struct.pack_into('>IHHII',xex,0x80,16,0,1,len(pe),0)
    return xex

class PdataTests(unittest.TestCase):
    def test_big_endian_raw_offset_and_final_record(self):
        self.assertEqual(module.extract_pdata_functions_from_xex(fixture()),[0x82000100,0x82000120])
    def test_reject_non_xex(self):
        self.assertEqual(module.extract_pdata_functions_from_xex(bytes(0x100)),[])
    def test_no_partial_record(self):
        data=fixture()
        struct.pack_into('<II',data,0x100+0x98+8,15,0x1000)
        self.assertEqual(module.extract_pdata_functions_from_xex(data),[0x82000100])

if __name__=='__main__': unittest.main()
