import argparse
from copy import deepcopy
from hashlib import sha256
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory, TemporaryFile
from uuid import uuid4
import zlib


ARCHIVE_DIRECTORIES = ("control", "exefs", "logo", "romfs", "mono")
ARTIFACTS = ("layout", "symbols", "carafe-runtime.bin")
ARCHIVE_MAGIC = b"CRFRUN01"
ARCHIVE_INDEX_LIMIT = 16 << 20
BUFFER_SIZE = 1 << 20
DXVK_DLLS = ("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
EXCLUDED_WINE_DLLS = frozenset({"winebox64.dll", "winebox64ec.dll"})


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def digest(path):
    with path.open("rb") as stream:
        return sha256_from_stream(stream)


def sha256_from_stream(stream):
    hasher = sha256()
    for data in iter(lambda: stream.read(BUFFER_SIZE), b""):
        hasher.update(data)
    return hasher.hexdigest()


def copy_file(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)


def copy_resources(source, destination, suffix):
    files = sorted(source.glob(f"*{suffix}"))
    if not files:
        raise ValueError(f"No {suffix} resources in {source}")
    for file in files:
        copy_file(file, destination / file.name)


def file_inventory(root):
    return sorted(path for path in root.rglob("*") if path.is_file())


def ignore_excluded_wine_dlls(_directory, names):
    return [name for name in names if name.casefold() in EXCLUDED_WINE_DLLS]


def manifest_path(folder, name):
    path = PurePosixPath(folder) / name
    if (
        path.is_absolute() or ".." in path.parts or "\\" in str(path)
        or ":" in str(path) or not name or PurePosixPath(name).name != name
    ):
        raise ValueError(f"Invalid Horizon DLL manifest path: {path}")
    return path.as_posix()


class WineLayout:
    def __init__(self, path):
        self.path = path
        self.manifest_file = path / "horizon-dlls" / "manifest.json"
        self.manifest = read_json(self.manifest_file)
        self.entries = {}
        self.replaced = set()
        for entry in self.manifest["files"]:
            relative = manifest_path(entry["path"], entry["name"])
            if entry["name"].casefold() in EXCLUDED_WINE_DLLS:
                continue
            if relative in self.entries:
                raise ValueError(f"Duplicate Horizon DLL manifest entry: {relative}")
            self.entries[relative] = entry

    def replace(self, source, folder, architecture=None, allow_new_dxvk=False):
        name = source.name
        relative = manifest_path(folder, name)
        entry = self.entries.get(relative)
        if entry is None and allow_new_dxvk:
            entry = deepcopy(self.entries[manifest_path(folder, "d3d9.dll")])
            entry["name"] = name
            entry["url"] = entry["url"].removesuffix("d3d9.dll") + name
            if "compressed" in entry:
                info = entry["compressed"]
                info["url"] = info["url"].removesuffix("d3d9.dll.z") + name + ".z"
            self.entries[relative] = entry
        if entry is None:
            raise ValueError(f"No Horizon DLL manifest entry for {relative}")
        if architecture:
            entry["arch"] = architecture
        destination = self.path / relative
        copy_file(source, destination)
        self.replaced.add(relative)
        entry.update(size=destination.stat().st_size, sha256=digest(destination))
        if allow_new_dxvk and "compressed" in entry:
            compressed = zlib.compress(destination.read_bytes(), 9)
            entry["compressed"].update(size=len(compressed), sha256=sha256(compressed).hexdigest())

    def stage_dxvk(self, directory):
        for system, architecture in (("system32", "x86_64"), ("syswow64", "i386")):
            folder = f"drive_c/windows/{system}"
            for name in DXVK_DLLS:
                source = directory / "stage" / "switch" / "wine" / folder / name
                self.replace(source, folder, architecture, allow_new_dxvk=True)
        for folder in ("drive_c/dxvk", "drive_c/dxvk64"):
            shutil.rmtree(self.path / folder, ignore_errors=True)
            self.entries = {path: entry for path, entry in self.entries.items() if not path.startswith(folder + "/")}

    def verify(self):
        if not self.entries:
            raise ValueError("Empty Horizon DLL manifest")
        for relative, entry in self.entries.items():
            path = self.path / relative
            if relative not in self.replaced and (
                not path.is_file() or path.stat().st_size != entry["size"] or digest(path) != entry["sha256"]
            ):
                raise ValueError(f"Horizon DLL manifest mismatch: {path}")
        self.manifest["files"] = list(self.entries.values())
        write_json(self.manifest_file, self.manifest)

    def refresh_folder(self, folder):
        prefix = folder.rstrip("/") + "/"
        updated = False
        for relative, entry in self.entries.items():
            if not relative.startswith(prefix):
                continue
            path = self.path / relative
            new_digest = digest(path)
            if new_digest == entry["sha256"]:
                continue
            entry.update(size=path.stat().st_size, sha256=new_digest)
            if "compressed" in entry:
                compressed = zlib.compress(path.read_bytes(), 9)
                entry["compressed"].update(size=len(compressed), sha256=sha256(compressed).hexdigest())
            updated = True
        if updated:
            self.manifest["files"] = list(self.entries.values())
            write_json(self.manifest_file, self.manifest)


def check_header(path, offset, expected):
    with path.open("rb") as source:
        source.seek(offset)
        if source.read(len(expected)) != expected:
            raise ValueError(f"Invalid Switch runtime header: {path}")


def stage_layout(args):
    pending = args.pending
    layout = pending / "layout"
    for name in ARCHIVE_DIRECTORIES:
        (layout / name).mkdir(parents=True, exist_ok=True)
    wine_root = layout / "romfs" / "switch" / "wine"
    check_header(wine_root / "carafe-runtime.nro", 16, b"NRO0")
    elf = pending / "symbols" / "carafe-runtime.elf"
    check_header(elf, 0, b"\x7fELF\x02\x01")
    check_header(elf, 18, b"\xb7\x00")

    shutil.copytree(args.prebuilt, wine_root.parent, dirs_exist_ok=True, ignore=ignore_excluded_wine_dlls)
    wine = WineLayout(wine_root)
    native_system = "drive_c/windows/system32"
    guest_system = "drive_c/windows/syswow64"
    for name in ("libwow64fex.dll", "libarm64ecfex.dll"):
        wine.replace(pending / "fex" / name, native_system)
    for architecture, destination in (("aarch64-windows", native_system), ("i386-windows", guest_system)):
        dlls = sorted((pending / "wine-pe" / architecture).glob("*.dll"))
        if not dlls:
            raise ValueError(f"No rebuilt Wine PE DLLs for {architecture}")
        for dll in dlls:
            wine.replace(dll, destination)
    wine.stage_dxvk(args.dxvk)
    if args.dxwrapper:
        wrapper = args.dxwrapper / "switch" / "wine"
        wine.replace(wrapper / guest_system / "ddraw.dll", guest_system)
        for name in ("dxwrapper.dll", "dxwrapper.ini"):
            copy_file(wrapper / guest_system / name, wine_root / guest_system / name)
        copy_file(wrapper / "licenses" / "dxwrapper.txt", wine_root / "licenses" / "dxwrapper.txt")
    wine.verify()
    subprocess.run(
        [sys.executable, str(Path(__file__).with_name("flatten-i386-nops.py")), str(wine_root / guest_system)],
        check=True,
    )
    wine.refresh_folder(guest_system)

    if args.loader:
        for name in ("main", "main.npdm"):
            copy_file(args.loader / name, layout / "exefs" / name)
        check_header(layout / "exefs" / "main", 0, b"NSO0")
        check_header(layout / "exefs" / "main.npdm", 0, b"META")
    if args.mono:
        shutil.copytree(args.mono, layout / "mono", dirs_exist_ok=True)
    for name in ("NintendoLogo.png", "StartupMovie.gif"):
        copy_file(args.switch_art / name, layout / "logo" / name)
        copy_file(args.switch_art / name, layout / "romfs" / "carafe" / "loading" / name)
    copy_resources(args.overlay_fonts, layout / "romfs" / "carafe" / "fonts", ".ttf")
    copy_file(args.overlay_fonts / "OFL.txt", wine_root / "licenses" / "MPLUS1p-OFL-1.1.txt")
    copy_file(Path(os.environ["DEVKITPRO"]) / "libnx" / "default_icon.jpg",
              layout / "control" / "icon_AmericanEnglish.dat")
    copy_resources(args.wine_source / "fonts", wine_root / "share" / "wine" / "fonts", ".ttf")
    copy_resources(args.wine_source / "fonts", wine_root / "drive_c" / "windows" / "fonts", ".ttf")
    copy_resources(args.wine_source / "nls", wine_root / "share" / "wine" / "nls", ".nls")
    copy_file(args.wine_source / "COPYING.LIB", wine_root / "licenses" / "Wine-LGPL-2.1.txt")

    manifest = wine_root / "build-manifest.json"
    write_json(manifest, {
        "wine": args.wine_revision,
        "system-dxvk": read_json(args.dxvk / "system-dxvk.json"),
        "files": {
            path.relative_to(wine_root).as_posix(): digest(path)
            for path in file_inventory(wine_root) if path != manifest
        },
    })
    (layout / ".layout-generation").write_text(uuid4().hex, encoding="ascii")


def archive_entry(layout, source, payload):
    offset = payload.tell()
    hasher = sha256()
    compressor = zlib.compressobj(wbits=-zlib.MAX_WBITS)
    size = 0
    with source.open("rb") as stream:
        for block in iter(lambda: stream.read(BUFFER_SIZE), b""):
            size += len(block)
            hasher.update(block)
            payload.write(compressor.compress(block))
    payload.write(compressor.flush())
    return {
        "path": source.relative_to(layout).as_posix(),
        "size": size,
        "packed": payload.tell() - offset,
        "offset": offset,
        "sha256": hasher.hexdigest(),
    }


def pack_runtime(layout, destination):
    with TemporaryFile(dir=destination.parent) as payload:
        entries = [
            archive_entry(layout, path, payload)
            for directory in ARCHIVE_DIRECTORIES
            for path in file_inventory(layout / directory)
        ]
        index = json.dumps({"files": entries}, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        if len(index) > ARCHIVE_INDEX_LIMIT:
            raise ValueError("Carafe runtime archive index is too large")
        payload.seek(0)
        with destination.open("wb") as archive:
            archive.write(ARCHIVE_MAGIC)
            archive.write(struct.pack("<Q", len(index)))
            archive.write(index)
            shutil.copyfileobj(payload, archive, BUFFER_SIZE)


def publish(pending, output):
    with TemporaryDirectory(prefix=".carafe-", dir=output) as directory:
        temporary = Path(directory)
        previous = temporary / "previous"
        previous.mkdir()
        prepared = temporary / "prepared"
        prepared.mkdir()
        for name in ARTIFACTS:
            source = pending / name
            if source.is_dir():
                shutil.copytree(source, prepared / name)
            else:
                shutil.copy2(source, prepared / name)
        if owner := os.environ.get("CARAFE_OUTPUT_OWNER"):
            user, group = map(int, owner.split(":"))
            for path in prepared.rglob("*"):
                os.chown(path, user, group)

        backed_up = []
        installed = []
        try:
            for name in ARTIFACTS:
                target = output / name
                if target.exists() or target.is_symlink():
                    target.rename(previous / name)
                    backed_up.append(name)
                (prepared / name).rename(target)
                installed.append(name)
        except OSError:
            for name in reversed(installed):
                (output / name).rename(prepared / name)
            for name in reversed(backed_up):
                (previous / name).rename(output / name)
            raise


def main():
    parser = argparse.ArgumentParser(description="Publish the Carafe Switch runtime layout and desktop archive")
    for name in ("pending", "output", "prebuilt", "wine_source"):
        parser.add_argument(name, type=Path)
    parser.add_argument("wine_revision")
    parser.add_argument("switch_art", type=Path)
    parser.add_argument("overlay_fonts", type=Path)
    parser.add_argument("dxvk", type=Path)
    for name in ("loader", "mono", "dxwrapper"):
        parser.add_argument(f"--{name}", type=Path)
    args = parser.parse_args()
    try:
        stage_layout(args)
        pack_runtime(args.pending / "layout", args.pending / "carafe-runtime.bin")
        publish(args.pending, args.output)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Carafe runtime layout: {error}\n")


if __name__ == "__main__":
    main()
