from pathlib import Path, PurePosixPath
import posixpath
import shutil
import sys
import tarfile

INSTALL_PATH = Path('switch/wine/drive_c/windows/mono/mono-2.0')
RUNTIME_ARCHES = ('x86', 'x86_64')
NATIVE_LIBRARIES = {
    'MonoPosixHelper.dll', 'libmono-btls-shared.dll', 'PresentationNative_cor3.dll',
    'wpfgfx_cor3.dll', 'wmwpfdwhelper.dll',
}
EXCLUDED_ASSEMBLIES = (
    'Microsoft.Build', 'Microsoft.CodeAnalysis', 'Microsoft.DirectX',
    'Microsoft.Xna.', 'WineMono.FNA', 'WineMono.XBuild',
)


def is_runtime_file(path):
    parts = path.parts
    if parts[0] == 'bin':
        return len(parts) == 2 and parts[1] in {f'libmono-2.0-{arch}.dll' for arch in RUNTIME_ARCHES}
    if parts[:2] == ('etc', 'mono'):
        return len(parts) >= 3 and parts[2] != 'mconfig'
    if parts[0] == 'lib' and len(parts) >= 2 and parts[1] in RUNTIME_ARCHES:
        return len(parts) == 3 and parts[2] in NATIVE_LIBRARIES
    if parts[:2] != ('lib', 'mono') or len(parts) < 4:
        return False
    if parts[2] not in ('gac', '4.5') or path.name.startswith(EXCLUDED_ASSEMBLIES):
        return False
    if parts[2] == '4.5' and len(parts) > 4 and parts[3] != 'Facades':
        return False
    return path.name.endswith(('.dll', '.dll.config'))


def stage_wine_mono(archive, destination, archive_root):
    with tarfile.open(archive, 'r:xz') as source:
        members = {}
        links = {}
        selected = {}
        seen = set()
        for member in source.getmembers():
            path = PurePosixPath(member.name)
            if (len(path.parts) < 2 or path.parts[0] != archive_root or
                    '\\' in member.name or ':' in member.name or
                    '..' in path.parts or member.name.startswith('/')):
                if member.name not in (archive_root, archive_root + '/'):
                    raise ValueError(f'Invalid Wine Mono path: {member.name}')
                continue
            if member.name in members:
                raise ValueError(f'Duplicate Wine Mono path: {member.name}')
            members[member.name] = member
            if member.issym():
                if '\\' in member.linkname or ':' in member.linkname or member.linkname.startswith('/'):
                    raise ValueError(f'Invalid Wine Mono link: {member.name}')
                link_target = posixpath.normpath(posixpath.join(posixpath.dirname(member.name), member.linkname))
                if not link_target.startswith(archive_root + '/'):
                    raise ValueError(f'Invalid Wine Mono link: {member.name}')
                links[member.name] = link_target
            elif not (member.isfile() or member.isdir()):
                raise ValueError(f'Unsupported Wine Mono member: {member.name}')
            relative = PurePosixPath(*path.parts[1:])
            if member.isdir() or not is_runtime_file(relative):
                continue
            folded = relative.as_posix().casefold()
            if folded in seen:
                raise ValueError(f'Duplicate Wine Mono path: {member.name}')
            seen.add(folded)
            selected[relative] = member.name

        required = {f'bin/libmono-2.0-{arch}.dll' for arch in RUNTIME_ARCHES}
        required.update(('lib/mono/4.5/mscorlib.dll', 'etc/mono/config', 'etc/mono/4.5/machine.config'))
        if not required <= {path.as_posix() for path in selected}:
            raise ValueError('Wine Mono archive lacks required runtime files')
        for name in links:
            visited = set()
            original = name
            while original in links:
                if original in visited:
                    raise ValueError(f'Cyclic Wine Mono link: {name}')
                visited.add(original)
                original = links[original]
            if original not in members or not members[original].isfile():
                raise ValueError(f'Invalid Wine Mono link: {name}')
            links[name] = original

        destination.mkdir(parents=True, exist_ok=False)
        copies = {}
        for relative, name in selected.items():
            copies.setdefault(links.get(name, name), []).append(relative)
        for original in sorted(copies, key=lambda name: members[name].offset_data):
            paths = copies[original]
            target = destination.joinpath(*paths[0].parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            with source.extractfile(members[original]) as payload, target.open('wb') as output:
                shutil.copyfileobj(payload, output)
            for relative in paths[1:]:
                alias = destination.joinpath(*relative.parts)
                alias.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(target, alias)

    return len(selected)


if __name__ == '__main__':
    archive, stage, version = sys.argv[1:]
    destination = Path(stage) / INSTALL_PATH
    count = stage_wine_mono(Path(archive), destination, f'wine-mono-{version}')
    license_path = Path(stage) / 'switch/wine/licenses/WineMono.txt'
    license_path.parent.mkdir(parents=True)
    shutil.copyfile(Path(__file__).with_name('WineMono.txt'), license_path)
    print(f'Wine Mono {version}: staged {count} runtime files')
