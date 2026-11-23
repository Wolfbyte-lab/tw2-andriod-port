"""Inspect a local XEX without decrypting, executing or uploading it."""
import argparse
import hashlib
import json
import struct
from pathlib import Path

KNOWN_SHA256 = {
    'bea7c7d831ce285785fd47e2f7f0835db29316b216459d8d249ed0255f3c8ad0':
        'v1ab1/witcher2nx PL/RU version 0.0.0.4',
}

def inspect(path):
    data = path.read_bytes()
    if len(data) < 24 or data[:4] != b'XEX2':
        raise ValueError('Not a complete XEX2 fixed header')
    count = struct.unpack_from('>I', data, 20)[0]
    if count > (len(data) - 24) // 8:
        raise ValueError('Truncated optional-header table')
    result = {'file': path.name, 'size': len(data),
              'sha256': hashlib.sha256(data).hexdigest()}
    for i in range(count):
        key, value = struct.unpack_from('>II', data, 24 + 8 * i)
        if key == 0x00040006:  # XEX_HEADER_EXECUTION_INFO, 24-byte payload
            if value > len(data) - 24:
                raise ValueError('Truncated execution-info header')
            media, version, base_version, title = struct.unpack_from('>IIII', data, value)
            result.update(media_id=f'{media:08X}', title_id=f'{title:08X}',
                          version_raw=f'{version:08X}', base_version_raw=f'{base_version:08X}',
                          disc_number=data[value+18], disc_count=data[value+19])
        elif key == 0x00010100:
            result['entry_point'] = f'{value:08X}'
    result['known_exact_match'] = KNOWN_SHA256.get(result['sha256'])
    result['note'] = 'An exact hash match is required before reusing address-specific maps. Title ID alone is insufficient.'
    return result

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xex', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(inspect(args.xex), indent=2))
    except (OSError, ValueError, struct.error) as exc:
        parser.exit(1, f'Cannot inspect XEX: {exc}\n')

if __name__ == '__main__':
    main()
