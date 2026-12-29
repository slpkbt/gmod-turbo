"""Check the shipped binaries directly from one or two Windows Release ZIPs."""
import hashlib
import sys
import zipfile
from pathlib import Path

import pefile


def check(path):
    root = 'GModTurbo-x64/bin/win64/'
    exports = Path(__file__).resolve().parents[1] / 'src/d3d9.def'
    required = {name.strip() for name in exports.read_text().split('EXPORTS', 1)[1].splitlines() if name.strip()}
    with zipfile.ZipFile(path) as archive:
        assert archive.testzip() is None, 'CRC mismatch'
        for name in ('d3d9.dll', 'gmodturbo_probe.exe', 'GModTurbo.Update.exe', 'd3d9_dxvk.dll'):
            data = archive.read(root + name)
            pe = pefile.PE(data=data, fast_load=True)
            pe.parse_data_directories(directories=[0, 1, 6])
            assert pe.FILE_HEADER.Machine == 0x8664, name
            assert pe.OPTIONAL_HEADER.Magic == 0x20B, name
            if name != 'd3d9_dxvk.dll':
                imports = {item.dll.decode().lower() for item in getattr(pe, 'DIRECTORY_ENTRY_IMPORT', [])}
                assert not any(k in lib for k in ('libgcc', 'libstdc', 'winpthread', 'mingw') for lib in imports), imports
                assert b'.pdb' not in data.lower(), name
                assert not any(section.Name.startswith(b'.debug') for section in pe.sections), name
            if name == 'd3d9.dll':
                exported = {e.name.decode() for e in pe.DIRECTORY_ENTRY_EXPORT.symbols if e.name}
                assert required <= exported, required - exported
                print('Required exports:', len(required))
            print(name, hashlib.sha256(data).hexdigest())
            pe.close()
    return hashlib.sha256(path.read_bytes()).hexdigest()


if __name__ == '__main__':
    paths = [Path(arg) for arg in sys.argv[1:]] or [Path('dist/GModTurbo-x64.zip')]
    hashes = {check(path) for path in paths}
    assert len(hashes) == 1, hashes
    print('PASS Release x64 ZIP', hashes.pop())
