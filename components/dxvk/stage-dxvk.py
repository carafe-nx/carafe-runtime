import json
import re
import struct
import subprocess
import sys
from pathlib import Path


def set_direct3d9_file_version(path):
    data = bytearray(path.read_bytes())
    version = (5, 3, 1, 904)
    major_minor = (version[0] << 16) | version[1]
    build_revision = (version[2] << 16) | version[3]
    fixed_file_info_signature = struct.pack('<I', 0xFEEF04BD)
    offset = data.find(fixed_file_info_signature)
    if offset < 0:
        raise ValueError(f'{path} has no version resource')
    while offset >= 0:
        struct.pack_into('<IIII', data, offset + 8, major_minor, build_revision, major_minor, build_revision)
        offset = data.find(fixed_file_info_signature, offset + 4)
    version_text = '.'.join(map(str, version))
    for original in ('10.0.17763.1 (WinBuild.160101.0800)', '10.0.17763.1'):
        data = data.replace(original.encode('utf-16-le'), version_text.ljust(len(original)).encode('utf-16-le'))
    path.write_bytes(data)


source_dir, output_dir = map(Path, sys.argv[1:])
set_direct3d9_file_version(output_dir / 'stage/switch/wine/drive_c/windows/syswow64/d3d9.dll')
definition = source_dir / 'meson.build'
version = re.search(r"project\('dxvk'.*?version\s*:\s*'([^']+)'", definition.read_text(encoding='utf-8'))
if not version:
    sys.exit(f'{definition} has no DXVK version')
revision = subprocess.check_output(['git', '-C', str(source_dir), 'rev-parse', 'HEAD'], text=True).strip()
metadata = {'version': version.group(1), 'revision': revision}
(output_dir / 'system-dxvk.json').write_text(json.dumps(metadata, indent=2) + '\n', encoding='utf-8')
