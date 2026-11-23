"""Check final APK ZIP requirements that signatures and zipalign alone miss."""
import struct
import sys
import zipfile
from pathlib import Path


def verify(path):
    path = Path(path)
    with zipfile.ZipFile(path) as apk:
        assert apk.testzip() is None, 'Corrupt ZIP entry'
        names = apk.namelist()
        assert len(names) == len(set(names)), 'Duplicate ZIP entries'
        assert 'AndroidManifest.xml' in names and 'classes.dex' in names
        resource = apk.getinfo('resources.arsc')
        assert resource.compress_type == zipfile.ZIP_STORED, 'resources.arsc must be STORED for target API30+'
        with path.open('rb') as raw:
            raw.seek(resource.header_offset)
            header = raw.read(30)
            name_len, extra_len = struct.unpack_from('<HH', header, 26)
            offset = resource.header_offset + 30 + name_len + extra_len
        assert offset % 4 == 0, 'resources.arsc must be 4-byte aligned'
        required = {'libtw2_rex_diagnostic.so','librexruntime.so','libSDL3.so','libmspack.so','liblibavcodec.so','liblibavutil.so'}
        native = {Path(n).name for n in names if n.startswith('lib/arm64-v8a/')}
        assert native == required, 'Native library set differs'
        assert len([n for n in names if n.startswith('assets/notices/')]) >= 18
    print('APK ZIP checks passed:', path.name)


if __name__ == '__main__':
    verify(sys.argv[1])
