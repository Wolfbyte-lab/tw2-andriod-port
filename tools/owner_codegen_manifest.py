"""Write an exact-input manifest using separately sourced owner hint records.

Does not copy the executable, invoke codegen, or run game code. The runtime
callback evidence is distinct from direct-branch evidence, never a foreign map.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

OWNER_SHA256 = '7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0'
ROOT = Path(__file__).resolve().parents[1]


def read_targets(paths):
    seen = set()
    groups = []
    for path in paths:
        record = json.loads(path.read_text())
        if record.get('input_sha256') != OWNER_SHA256:
            raise ValueError('Hint record belongs to a different input')
        targets = []
        for hint in record['hints']:
            target = hint['target']
            if not re.fullmatch(r'0x8[0-9a-fA-F]{7}', target):
                raise ValueError('Invalid guest target')
            address = int(target, 16)
            if address % 4:
                raise ValueError('Unaligned guest target')
            if address in seen:
                raise ValueError('Duplicate guest target')
            seen.add(address)
            targets.append(f'0x{address:08X}')
        groups.append((path.name, targets))
    return groups


def write_manifest(xex, output, records):
    xex = xex.resolve()
    digest = hashlib.sha256(xex.read_bytes()).hexdigest()
    if digest != OWNER_SHA256:
        raise ValueError('Executable digest does not match the identified input')
    groups = read_targets(records)
    text = ('[project]\nname = "tw2_probe"\nsdk_version = "0.10.0"\n'
            f'game_root = {json.dumps(str(xex.parent))}\n\n'
            '[entrypoint]\nout_directory_path = "generated"\n'
            f'file_path = {json.dumps(str(xex))}\n\n[entrypoint.functions]\n')
    for name, targets in groups:
        # Names are explanatory comments only, not instructions or TOML values.
        text += '\n# ' + name.replace('\n', ' ').replace('\r', ' ') + '\n'
        text += ''.join(f'"{target}" = {{}}\n' for target in targets)
    with output.open('x') as dest:
        dest.write(text)
    return sum(len(targets) for _, targets in groups)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xex', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, required=True, help='New private manifest file')
    args = parser.parse_args()
    records = [ROOT/'tools/sdk-patches/owner-branch-hints.json',
               ROOT/'real-runtime/host-validation/runtime-target-hints.json']
    try:
        count = write_manifest(args.xex, args.manifest, records)
    except (OSError, ValueError, KeyError) as exc:
        parser.exit(1, str(exc)+'\n')
    print(f'Wrote {count} exact-input targets. No codegen or game execution.')


if __name__ == '__main__':
    main()
