#!/usr/bin/env python3
import argparse
from collections import deque
from pathlib import Path
import struct
import sys
import unicodedata
import zlib

HEADER_FORMAT = "<8sIIIIIIQQQII"
ENTRY_FORMAT = "<IIIIIIIIIIQQQ"
HEADER_SIZE = 64
ENTRY_SIZE = 64
MAGIC = b"CRFPK001"
VERSION = 1
BLOCK_SIZE = 65536
KIND_FILE = 1
KIND_DIR = 2
COMPRESSION_NONE = 0
NO_PARENT = 0xFFFFFFFF
EMPTY_BUCKET = 0xFFFFFFFF


def fnv1a_64(data: bytes) -> int:
    value = 14695981039346656037
    prime = 1099511628211
    mask = 0xFFFFFFFFFFFFFFFF
    for byte in data:
        value = ((value ^ byte) * prime) & mask
    return value


def normalize_component(name: str) -> str:
    return unicodedata.normalize("NFC", name)


def build_tree(input_dir: Path):
    entries = [{
        "parent_index": NO_PARENT,
        "first_child": 0,
        "child_count": 0,
        "name": b"",
        "key": b"",
        "kind": KIND_DIR,
        "source": input_dir,
        "logical_size": 0,
        "data_offset": 0,
        "hash": fnv1a_64(b""),
    }]
    seen_keys = {b""}
    queue = deque([(0, input_dir, "")])
    while queue:
        parent_idx, dir_path, rel_prefix = queue.popleft()
        raw_children = list(dir_path.iterdir())
        children_info = []
        for child in raw_children:
            if child.is_symlink():
                raise ValueError(f"Symlinks are not supported in game.pak: {child}")
            if not (child.is_dir() or child.is_file()):
                raise ValueError(f"Unsupported entry type in game.pak: {child}")
            norm_name = normalize_component(child.name)
            rel_path = f"{rel_prefix}/{norm_name}" if rel_prefix else norm_name
            key_str = rel_path.lower()
            key_bytes = key_str.encode("utf-8")
            name_bytes = norm_name.encode("utf-8")
            if key_bytes in seen_keys:
                raise ValueError(f"Case-insensitive path collision: {rel_path}")
            seen_keys.add(key_bytes)
            kind = KIND_DIR if child.is_dir() else KIND_FILE
            logical_size = child.stat().st_size if kind == KIND_FILE else 0
            children_info.append((key_bytes, name_bytes, kind, child, rel_path, logical_size))
        children_info.sort(key=lambda item: (item[0], item[1]))
        first_child = len(entries) if children_info else 0
        entries[parent_idx]["first_child"] = first_child
        entries[parent_idx]["child_count"] = len(children_info)
        for key_bytes, name_bytes, kind, child, rel_path, logical_size in children_info:
            idx = len(entries)
            entries.append({
                "parent_index": parent_idx,
                "first_child": 0,
                "child_count": 0,
                "name": name_bytes,
                "key": key_bytes,
                "kind": kind,
                "source": child,
                "logical_size": logical_size,
                "data_offset": 0,
                "hash": fnv1a_64(key_bytes),
            })
            if kind == KIND_DIR:
                queue.append((idx, child, rel_path))
    return entries


def build_string_table(entries):
    table = bytearray()
    offsets = {}
    for entry in entries:
        for field in ("name", "key"):
            value = entry[field]
            if value not in offsets:
                offsets[value] = len(table)
                table.extend(value)
                table.append(0)
            entry[f"{field}_offset"] = offsets[value]
            entry[f"{field}_length"] = len(value)
    return bytes(table)


def build_hash_table(entries):
    bucket_count = 16
    target = max(16, len(entries) * 2)
    while bucket_count < target:
        bucket_count *= 2
    buckets = [EMPTY_BUCKET] * bucket_count
    mask = bucket_count - 1
    for idx, entry in enumerate(entries):
        slot = entry["hash"] & mask
        while buckets[slot] != EMPTY_BUCKET:
            slot = (slot + 1) & mask
        buckets[slot] = idx
    return bucket_count, struct.pack(f"<{bucket_count}I", *buckets)


def pack(input_dir: Path, output_pak: Path):
    if not input_dir.is_dir():
        raise ValueError(f"Input directory does not exist: {input_dir}")
    entries = build_tree(input_dir)
    string_table = build_string_table(entries)
    bucket_count, buckets_bytes = build_hash_table(entries)

    index_offset = HEADER_SIZE
    index_size = len(entries) * ENTRY_SIZE + len(buckets_bytes) + len(string_table)
    data_offset = index_offset + index_size

    cursor = data_offset
    for entry in entries:
        if entry["kind"] == KIND_FILE:
            entry["data_offset"] = cursor
            cursor += entry["logical_size"]

    index_buf = bytearray()
    for entry in entries:
        index_buf.extend(struct.pack(
            ENTRY_FORMAT,
            entry["parent_index"],
            entry["first_child"],
            entry["child_count"],
            entry["name_offset"],
            entry["name_length"],
            entry["key_offset"],
            entry["key_length"],
            entry["kind"],
            COMPRESSION_NONE,
            0,
            entry["data_offset"],
            entry["logical_size"],
            entry["hash"],
        ))
    index_buf.extend(buckets_bytes)
    index_buf.extend(string_table)
    index_crc32 = zlib.crc32(index_buf) & 0xFFFFFFFF

    header_bytes = struct.pack(
        HEADER_FORMAT,
        MAGIC,
        VERSION,
        0,
        BLOCK_SIZE,
        len(entries),
        len(string_table),
        bucket_count,
        index_offset,
        index_size,
        data_offset,
        index_crc32,
        0,
    )

    output_pak.parent.mkdir(parents=True, exist_ok=True)
    with output_pak.open("wb") as out:
        out.write(header_bytes)
        out.write(index_buf)
        chunk_size = 1024 * 1024
        for entry in entries:
            if entry["kind"] == KIND_FILE:
                with entry["source"].open("rb") as src:
                    while True:
                        chunk = src.read(chunk_size)
                        if not chunk:
                            break
                        out.write(chunk)
    return len(entries)


def verify_pak(input_dir: Path, output_pak: Path):
    file_size = output_pak.stat().st_size
    if file_size < HEADER_SIZE:
        raise ValueError("Packed file smaller than header")
    with output_pak.open("rb") as fp:
        header_bytes = fp.read(HEADER_SIZE)
        (magic, version, flags, block_size, entry_count, string_table_size,
         bucket_count, index_offset, index_size, data_offset, index_crc32,
         reserved) = struct.unpack(HEADER_FORMAT, header_bytes)
        if magic != MAGIC or version != VERSION or entry_count == 0:
            raise ValueError("Invalid header magic/version/entry_count")
        if index_offset + index_size > file_size:
            raise ValueError("Index out of file bounds")
        fp.seek(index_offset)
        index_buf = fp.read(index_size)
        if len(index_buf) != index_size:
            raise ValueError("Short index read")
        if (zlib.crc32(index_buf) & 0xFFFFFFFF) != index_crc32:
            raise ValueError("Index CRC32 mismatch")
        entries_end = entry_count * ENTRY_SIZE
        buckets_end = entries_end + bucket_count * 4
        if buckets_end + string_table_size != index_size:
            raise ValueError("Index size mismatch")
        strings = index_buf[buckets_end:]
        chunk_size = 1024 * 1024
        for idx in range(entry_count):
            entry = struct.unpack_from(ENTRY_FORMAT, index_buf, idx * ENTRY_SIZE)
            (parent_idx, first_child, child_count, name_off, name_len,
             key_off, key_len, kind, compression, _, e_data_off, e_size, e_hash) = entry
            if compression != COMPRESSION_NONE:
                raise ValueError(f"Unsupported compression {compression} at entry {idx}")
            if kind == KIND_FILE:
                if e_data_off < data_offset or e_data_off + e_size > file_size:
                    raise ValueError(f"File data out of bounds at entry {idx}")
                key_str = strings[key_off:key_off + key_len].decode("utf-8")
                src_path = input_dir / key_str
                if not src_path.is_file():
                    rel_parts = []
                    cur = idx
                    while cur != 0:
                        c_entry = struct.unpack_from(ENTRY_FORMAT, index_buf, cur * ENTRY_SIZE)
                        c_name = strings[c_entry[3]:c_entry[3] + c_entry[4]].decode("utf-8")
                        rel_parts.append(c_name)
                        cur = c_entry[0]
                    src_path = input_dir.joinpath(*reversed(rel_parts))
                fp.seek(e_data_off)
                remaining = e_size
                with src_path.open("rb") as src:
                    while remaining > 0:
                        to_read = min(chunk_size, remaining)
                        pak_chunk = fp.read(to_read)
                        src_chunk = src.read(to_read)
                        if pak_chunk != src_chunk:
                            raise ValueError(f"Byte mismatch in {src_path}")
                        remaining -= to_read
                    if src.read(1):
                        raise ValueError(f"Source file larger than pak entry: {src_path}")


def main(argv):
    parser = argparse.ArgumentParser(description="Pack a game directory into CRFPK001 game.pak")
    parser.add_argument("input_dir", type=Path)
    parser.add_argument("output_pak", type=Path)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args(argv)
    count = pack(args.input_dir, args.output_pak)
    if args.verify:
        verify_pak(args.input_dir, args.output_pak)
    print(f"Packed {count} entries into {args.output_pak}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
