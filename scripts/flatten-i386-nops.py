#!/usr/bin/env python3
import argparse
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


IMAGE_FILE_MACHINE_I386 = 0x014C
IMAGE_NT_OPTIONAL_HDR32_MAGIC = 0x010B
IMAGE_DIRECTORY_ENTRY_BASERELOC = 5
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_HIGH = 1
IMAGE_REL_BASED_LOW = 2
IMAGE_REL_BASED_DIR64 = 10

NOP_LINE = re.compile(r"^\s*([0-9a-fA-F]+):\s+((?:[0-9a-fA-F]{2}\s+)+)(nopl|nopw|nop)(?:\s|$)")


def find_objdump(requested):
    if requested:
        resolved = shutil.which(requested)
        if resolved:
            return resolved
        raise FileNotFoundError(f"objdump not found: {requested}")
    for candidate in ("llvm-objdump", "i686-w64-mingw32-objdump", "objdump"):
        resolved = shutil.which(candidate)
        if resolved:
            return resolved
    raise FileNotFoundError("No objdump executable found (tried llvm-objdump, i686-w64-mingw32-objdump, objdump)")


def collect_dlls(targets):
    files = []
    seen = set()
    for target in targets:
        if target.is_dir():
            candidates = sorted(p for p in target.iterdir() if p.is_file() and p.suffix.lower() == ".dll")
        elif target.is_file():
            candidates = [target]
        else:
            raise FileNotFoundError(f"Path not found: {target}")
        for candidate in candidates:
            resolved = candidate.resolve()
            if resolved not in seen:
                seen.add(resolved)
                files.append(candidate)
    return files


def parse_pe32(data, path):
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset + 24 > len(data) or data[pe_offset : pe_offset + 4] != b"PE\x00\x00":
        return None
    machine, section_count, _, _, _, optional_size, _ = struct.unpack_from("<HHIIIHH", data, pe_offset + 4)
    if machine != IMAGE_FILE_MACHINE_I386:
        return None
    optional_offset = pe_offset + 24
    if optional_offset + optional_size > len(data) or optional_size < 96:
        raise ValueError(f"{path}: truncated PE32 optional header")
    magic = struct.unpack_from("<H", data, optional_offset)[0]
    if magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC:
        raise ValueError(f"{path}: unexpected PE magic 0x{magic:04x}")
    image_base = struct.unpack_from("<I", data, optional_offset + 28)[0]
    checksum_offset = optional_offset + 64
    checksum = struct.unpack_from("<I", data, checksum_offset)[0]
    dir_count = struct.unpack_from("<I", data, optional_offset + 92)[0]
    reloc_rva = 0
    reloc_size = 0
    if dir_count > IMAGE_DIRECTORY_ENTRY_BASERELOC and optional_size >= 96 + (IMAGE_DIRECTORY_ENTRY_BASERELOC + 1) * 8:
        reloc_rva, reloc_size = struct.unpack_from("<II", data, optional_offset + 96 + IMAGE_DIRECTORY_ENTRY_BASERELOC * 8)
    section_table = optional_offset + optional_size
    if section_table + section_count * 40 > len(data):
        raise ValueError(f"{path}: truncated PE32 section table")
    sections = []
    for index in range(section_count):
        entry = section_table + index * 40
        virtual_size, virtual_address, raw_size, raw_pointer, _, _, _, _, characteristics = struct.unpack_from(
            "<IIIIIIHHI", data, entry + 8
        )
        sections.append((virtual_size, virtual_address, raw_size, raw_pointer, characteristics))
    return {
        "image_base": image_base,
        "optional_offset": optional_offset,
        "dir_count": dir_count,
        "checksum_offset": checksum_offset,
        "checksum": checksum,
        "reloc_rva": reloc_rva,
        "reloc_size": reloc_size,
        "sections": sections,
    }


def rva_to_offset(sections, rva, executable_only):
    for virtual_size, virtual_address, raw_size, raw_pointer, characteristics in sections:
        if executable_only and not (characteristics & IMAGE_SCN_MEM_EXECUTE):
            continue
        if raw_pointer == 0 or raw_size == 0:
            continue
        span = min(virtual_size, raw_size) if virtual_size else raw_size
        if virtual_address <= rva < virtual_address + span:
            return raw_pointer + (rva - virtual_address)
    return None


def collect_reloc_rvas(data, pe, path):
    reloc_rvas = set()
    reloc_rva = pe["reloc_rva"]
    reloc_size = pe["reloc_size"]
    if not reloc_rva or not reloc_size:
        return reloc_rvas
    reloc_offset = rva_to_offset(pe["sections"], reloc_rva, False)
    if reloc_offset is None:
        raise ValueError(f"{path}: cannot map .reloc RVA 0x{reloc_rva:x}")
    end = min(len(data), reloc_offset + reloc_size)
    pos = reloc_offset
    while pos + 8 <= end:
        page_rva, block_size = struct.unpack_from("<II", data, pos)
        if block_size == 0:
            break
        if block_size < 8 or pos + block_size > end:
            raise ValueError(f"{path}: invalid .reloc block size {block_size} at 0x{pos:x}")
        for entry_pos in range(pos + 8, pos + block_size, 2):
            entry = struct.unpack_from("<H", data, entry_pos)[0]
            reloc_type = entry >> 12
            if reloc_type == IMAGE_REL_BASED_ABSOLUTE:
                continue
            byte_rva = page_rva + (entry & 0x0FFF)
            if reloc_type == IMAGE_REL_BASED_DIR64:
                width = 8
            elif reloc_type in (IMAGE_REL_BASED_HIGH, IMAGE_REL_BASED_LOW):
                width = 2
            else:
                width = 4
            for offset in range(width):
                reloc_rvas.add(byte_rva + offset)
        pos += block_size
    return reloc_rvas


def run_objdump(objdump, path, raw, pe):
    result = subprocess.run([objdump, "-d", str(path)], capture_output=True, text=True)
    if result.returncode == 0:
        return result.stdout
    if pe["dir_count"] == 0:
        raise subprocess.CalledProcessError(result.returncode, result.args, result.stdout, result.stderr)
    stripped = bytearray(raw)
    struct.pack_into("<II", stripped, pe["optional_offset"] + 96, 0, 0)
    with TemporaryDirectory() as directory:
        temp_path = Path(directory) / path.name
        temp_path.write_bytes(stripped)
        fallback = subprocess.run([objdump, "-d", str(temp_path)], capture_output=True, text=True)
        if fallback.returncode != 0:
            raise subprocess.CalledProcessError(result.returncode, result.args, result.stdout, result.stderr)
        return fallback.stdout


def find_nops(objdump, path, raw, pe):
    stdout = run_objdump(objdump, path, raw, pe)
    matches = []
    for line in stdout.splitlines():
        match = NOP_LINE.match(line)
        if not match:
            continue
        ins_bytes = bytes.fromhex(match.group(2))
        if len(ins_bytes) < 3 or b"\x0f\x1f" not in ins_bytes:
            continue
        matches.append((int(match.group(1), 16), ins_bytes))
    return matches


def compute_pe_checksum(data, checksum_offset):
    buf = bytearray(data)
    struct.pack_into("<I", buf, checksum_offset, 0)
    if len(buf) & 1:
        buf.append(0)
    total = sum(struct.unpack_from(f"<{len(buf) // 2}H", buf))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (total + len(data)) & 0xFFFFFFFF


def process_dll(path, objdump, check_only):
    raw = path.read_bytes()
    pe = parse_pe32(raw, path)
    if pe is None:
        return False, 0
    nops = find_nops(objdump, path, raw, pe)
    if not nops:
        return True, 0
    reloc_rvas = collect_reloc_rvas(raw, pe, path)
    patches = []
    for va, ins_bytes in nops:
        rva = va - pe["image_base"]
        file_offset = rva_to_offset(pe["sections"], rva, True)
        if file_offset is None or file_offset + len(ins_bytes) > len(raw):
            raise ValueError(f"{path}: cannot map VA 0x{va:x} to executable file offset")
        if raw[file_offset : file_offset + len(ins_bytes)] != ins_bytes:
            raise ValueError(f"{path}: byte mismatch at VA 0x{va:x} (file offset 0x{file_offset:x})")
        if any((rva + i) in reloc_rvas for i in range(len(ins_bytes))):
            raise ValueError(f"{path}: 0F 1F NOP at VA 0x{va:x} overlaps .reloc")
        patches.append((file_offset, len(ins_bytes)))
    if check_only:
        return True, len(patches)
    patched = bytearray(raw)
    for file_offset, length in patches:
        patched[file_offset : file_offset + length] = b"\x90" * length
    if pe["checksum"] != 0:
        updated_checksum = compute_pe_checksum(patched, pe["checksum_offset"])
        struct.pack_into("<I", patched, pe["checksum_offset"], updated_checksum)
    path.write_bytes(patched)
    remaining = find_nops(objdump, path, bytes(patched), pe)
    if remaining:
        raise RuntimeError(f"{path}: {len(remaining)} 0F 1F NOP(s) remain after flattening")
    return True, len(patches)


def main():
    parser = argparse.ArgumentParser(description="Replace multi-byte 0F 1F NOPs with 0x90 in PE32 i386 DLLs")
    parser.add_argument("paths", nargs="+", type=Path, help="syswow64 directory or .dll file paths")
    parser.add_argument("--objdump", help="Path to objdump executable")
    parser.add_argument("--check", action="store_true", help="Verify zero 0F 1F NOPs without modifying files")
    args = parser.parse_args()
    try:
        objdump = find_objdump(args.objdump)
        dlls = collect_dlls(args.paths)
        processed = 0
        total_nops = 0
        for dll in dlls:
            is_pe32, count = process_dll(dll, objdump, args.check)
            if is_pe32:
                processed += 1
                total_nops += count
        if args.check:
            print(f"flatten-i386-nops: checked {processed} PE32 DLL(s), found {total_nops} 0F 1F NOP(s)")
            if total_nops:
                return 1
        else:
            print(f"flatten-i386-nops: processed {processed} PE32 DLL(s), replaced {total_nops} 0F 1F NOP(s)")
        return 0
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"flatten-i386-nops: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
