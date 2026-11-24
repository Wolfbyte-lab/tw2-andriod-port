"""Split generated registrar calls without changing their values or order.

No XEX or generated game code is uploaded by this tool. Outputs stay local.
"""
import argparse
from pathlib import Path
import re


def split(source, output, project, chunk_size=2000):
    if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', project):
        raise ValueError('Project must be a C++ identifier')
    if chunk_size < 1:
        raise ValueError('Chunk size must be positive')
    text = source.read_text()
    marker = '  registrar->SetFunction('
    pattern = r'  registrar->SetFunction\((0x[0-9A-Fa-f]+), (\w+)\);'
    pairs = re.findall(pattern, text)
    if not pairs or text.count(marker) != len(pairs):
        raise ValueError('Input has missing or unsupported registration calls')
    output.mkdir(parents=True, exist_ok=False)
    chunks = []
    for offset in range(0, len(pairs), chunk_size):
        group = pairs[offset:offset + chunk_size]
        name = project + '_register_chunk_' + str(len(chunks))
        chunks.append(name)
        code = '#include "' + project + '_pch.h"\n#include <rex/system/function_dispatcher.h>\n'
        for _, function in group:
            code += 'DECLARE_REX_FUNC(' + function + ');\n'
        code += 'void ' + name + '(rex::runtime::IModuleRegistrar* registrar) {\n'
        for address, function in group:
            code += '  registrar->SetFunction(' + address + ', ' + function + ');\n'
        (output / (name + '.cpp')).write_text(code + '}\n')
    code = '#include <rex/system/function_dispatcher.h>\n'
    for name in chunks:
        code += 'void ' + name + '(rex::runtime::IModuleRegistrar*);\n'
    code += 'void ' + project + '_RegisterFunctions(rex::runtime::IModuleRegistrar* registrar) {\n'
    for name in chunks:
        code += '  ' + name + '(registrar);\n'
    (output / (project + '_register_dispatch.cpp')).write_text(code + '}\n')
    restored = []
    for name in chunks:
        restored += re.findall(pattern, (output / (name + '.cpp')).read_text())
    if restored != pairs:
        raise ValueError('Registration sequence mismatch')
    return {'pairs': len(pairs), 'chunks': len(chunks), 'exact_sequence_verified': True}


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--project', required=True)
    p.add_argument('--chunk-size', type=int, default=2000)
    a = p.parse_args()
    print(split(a.source, a.output, a.project, a.chunk_size))
