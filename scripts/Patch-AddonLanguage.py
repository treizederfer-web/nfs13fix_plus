#!/usr/bin/env python3
"""Add NFS13Fix TEST MANUFACTURER / TEST CAR / TEST CAR 2 / SWAP CAR strings to all PC language bundles.

The game files are never modified. Patched UI/LANGUAGE bundles are written below
mods/<addon-folder>/UI/LANGUAGE so NFS13Fix's existing virtual-path loader can
supply them when the game requests the original language bundle.
"""
from __future__ import annotations

import argparse
import struct
import zlib
from pathlib import Path
from typing import Iterable

BUNDLE_MAGIC = b"bnd2"
BUNDLE_VERSION = 5
BUNDLE_PC_PLATFORM = 1
BUNDLE_HEADER_SIZE = 0x70
BUNDLE_ENTRY_SIZE = 0x48
LOCALIZED_TEXT_RESOURCE_TYPE = 0x201
FLAG_COMPRESSED = 0x01
FLAG_DEBUG_DATA = 0x02

TEST_STRINGS = (
    (2366055, "TEST MANUFACTURER"),
    (2366056, "TEST CAR"),
    (2366057, "NFS13Fix add-on vehicle test"),
    (2366058, "SWAP CAR"),
    (2366059, "TEST CAR 2"),
    (2366060, "NFS13Fix second add-on vehicle test"),
)


class PatchError(RuntimeError):
    pass


def u16(data: bytes | bytearray, offset: int) -> int:
    return struct.unpack_from("<H", data, offset)[0]


def u32(data: bytes | bytearray, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def put_u32(data: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", data, offset, value)


def align(value: int, boundary: int = 16) -> int:
    return (value + boundary - 1) & ~(boundary - 1)


def parse_localised_text(block: bytes) -> tuple[int, list[tuple[int, str]]]:
    if len(block) < 16:
        raise PatchError("LocalisedText block is shorter than its 16-byte header.")

    language, count, ids_offset, records_offset = struct.unpack_from("<4I", block, 0)
    ids_end = ids_offset + count * 4
    records_end = records_offset + count * 8
    if ids_offset < 16 or ids_end > len(block) or records_offset < 16 or records_end > len(block):
        raise PatchError("LocalisedText id/record arrays point outside the resource block.")

    rows: list[tuple[int, str]] = []
    previous_id = -1
    for index in range(count):
        string_id = u32(block, ids_offset + index * 4)
        text_offset, units = struct.unpack_from("<II", block, records_offset + index * 8)
        text_end = text_offset + units * 2
        if units < 1 or text_end > len(block):
            raise PatchError(f"LocalisedText record {index} points outside the resource block.")
        raw = block[text_offset:text_end]
        if raw[-2:] != b"\0\0":
            raise PatchError(f"LocalisedText record {index} is not NUL terminated.")
        try:
            value = raw[:-2].decode("utf-16le")
        except UnicodeDecodeError as exc:
            raise PatchError(f"LocalisedText record {index} is invalid UTF-16LE: {exc}") from exc
        if string_id < previous_id:
            raise PatchError("LocalisedText IDs are not sorted; refusing to rewrite the table.")
        previous_id = string_id
        rows.append((string_id, value))
    return language, rows


def build_localised_text(language: int, rows: Iterable[tuple[int, str]]) -> bytes:
    sorted_rows = sorted(rows, key=lambda row: row[0])  # stable: preserve duplicate-ID order
    count = len(sorted_rows)
    ids_offset = 16
    records_offset = ids_offset + count * 4
    text_offset = records_offset + count * 8

    ids_blob = bytearray()
    records_blob = bytearray()
    texts_blob = bytearray()

    for string_id, value in sorted_rows:
        encoded = value.encode("utf-16le") + b"\0\0"
        units = len(encoded) // 2
        ids_blob += struct.pack("<I", string_id)
        records_blob += struct.pack("<II", text_offset + len(texts_blob), units)
        texts_blob += encoded

    out = bytearray(struct.pack("<4I", language, count, ids_offset, records_offset))
    out += ids_blob
    out += records_blob
    out += texts_blob
    out += b"\0" * ((-len(out)) % 16)
    return bytes(out)


def patch_language_bundle(source: Path, destination: Path) -> tuple[int, int, int]:
    data = source.read_bytes()
    if len(data) < BUNDLE_HEADER_SIZE or data[:4] != BUNDLE_MAGIC:
        raise PatchError(f"{source}: not a complete bnd2 bundle.")
    version, platform = u16(data, 4), u16(data, 6)
    if version != BUNDLE_VERSION or platform != BUNDLE_PC_PLATFORM:
        raise PatchError(f"{source}: expected PC bnd2 v5, got version={version} platform={platform}.")

    flags = u32(data, 0x24)
    if not flags & FLAG_COMPRESSED:
        raise PatchError(f"{source}: expected a zlib-compressed language bundle.")
    if flags & FLAG_DEBUG_DATA:
        raise PatchError(f"{source}: debug-data bundles are not supported by this patcher.")

    resource_count = u32(data, 0x0C)
    entries_offset = u32(data, 0x10)
    table_end = entries_offset + resource_count * BUNDLE_ENTRY_SIZE
    if resource_count != 1 or entries_offset < BUNDLE_HEADER_SIZE or table_end > len(data):
        raise PatchError(f"{source}: expected exactly one valid resource-table entry.")

    entry = entries_offset
    resource_type = u32(data, entry + 0x3C)
    if resource_type != LOCALIZED_TEXT_RESOURCE_TYPE:
        raise PatchError(f"{source}: resource type is 0x{resource_type:X}, not LocalisedText (0x201).")

    import_offset = u32(data, entry + 0x38)
    import_count = u16(data, entry + 0x40)
    if import_offset != 0 or import_count != 0:
        raise PatchError(f"{source}: unexpected imports in LocalisedText resource.")

    for block_index in (1, 2, 3):
        inflated_size = u32(data, entry + 0x08 + 4 * block_index) & 0x0FFFFFFF
        if inflated_size:
            raise PatchError(f"{source}: unexpected non-empty memory block {block_index}.")

    block_offsets = struct.unpack_from("<4I", data, 0x14)
    block_size_word = u32(data, entry + 0x08)
    disk_size_word = u32(data, entry + 0x18)
    disk_offset = u32(data, entry + 0x28)
    expected_size = block_size_word & 0x0FFFFFFF
    disk_size = disk_size_word & 0x0FFFFFFF
    block_start = block_offsets[0] + disk_offset
    block_end = block_start + disk_size
    if not expected_size or block_end > len(data):
        raise PatchError(f"{source}: invalid compressed LocalisedText block bounds.")

    compressed = data[block_start:block_end]
    try:
        original_block = zlib.decompress(compressed)
    except zlib.error as exc:
        raise PatchError(f"{source}: cannot decompress LocalisedText block: {exc}") from exc
    if len(original_block) != expected_size:
        raise PatchError(f"{source}: inflated size mismatch ({len(original_block)} != {expected_size}).")

    language, rows = parse_localised_text(original_block)
    by_id: dict[int, str] = {}
    for string_id, value in rows:
        by_id.setdefault(string_id, value)

    added = 0
    for string_id, value in TEST_STRINGS:
        if string_id in by_id:
            if by_id[string_id] != value:
                raise PatchError(
                    f"{source}: string ID {string_id} already exists with different text "
                    f"({by_id[string_id]!r}); refusing to overwrite it."
                )
            continue
        rows.append((string_id, value))
        by_id[string_id] = value
        added += 1

    patched_block = build_localised_text(language, rows)
    # Verify the serialized table before touching the containing bundle.
    check_language, check_rows = parse_localised_text(patched_block)
    if check_language != language or len(check_rows) != len(rows):
        raise PatchError(f"{source}: internal LocalisedText round-trip verification failed.")
    for string_id, value in TEST_STRINGS:
        if dict(check_rows).get(string_id) != value:
            raise PatchError(f"{source}: string ID {string_id} failed round-trip verification.")

    patched_compressed = zlib.compress(patched_block, level=9)
    if len(patched_block) > 0x0FFFFFFF or len(patched_compressed) > 0x0FFFFFFF:
        raise PatchError(f"{source}: patched LocalisedText block exceeds the bnd2 size field.")

    # Rebuild the single-resource bundle: header + resource table + aligned block 0.
    out = bytearray(data[:table_end])
    new_block_start = align(table_end)
    out += b"\0" * (new_block_start - len(out))
    out += patched_compressed
    out += b"\0" * ((-len(out)) % 16)

    # Keep resource IDs/type/flags and all non-size metadata unchanged.
    old_inflated_word = block_size_word
    old_disk_word = disk_size_word
    put_u32(out, 0x14, new_block_start)
    put_u32(out, entry + 0x08, (old_inflated_word & 0xF0000000) | len(patched_block))
    put_u32(out, entry + 0x18, (old_disk_word & 0xF0000000) | len(patched_compressed))
    put_u32(out, entry + 0x28, 0)
    # With no debug-data flag, debug_offset is the end of the file.
    put_u32(out, 0x08, len(out))

    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_suffix(destination.suffix + ".tmp")
    temporary.write_bytes(out)
    temporary.replace(destination)
    return language, len(rows), added


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game-dir", type=Path, required=True, help="NFS Most Wanted 2012 installation directory")
    parser.add_argument("--mods-dir", type=Path, default=None, help="mods directory (defaults to <game-dir>/mods)")
    parser.add_argument("--addon-folder", default="ADDON_TEST_2000000001",
                        help="folder created below mods (default: ADDON_TEST_2000000001)")
    args = parser.parse_args()

    game_dir = args.game_dir.resolve()
    mods_dir = (args.mods_dir or (game_dir / "mods")).resolve()
    target_root = mods_dir / args.addon_folder / "UI" / "LANGUAGE"
    source_root = game_dir / "UI" / "LANGUAGE"

    if not game_dir.is_dir():
        raise PatchError(f"Game directory not found: {game_dir}")
    if not source_root.is_dir():
        raise PatchError(f"Language directory not found: {source_root}")

    print(f"Game: {game_dir}")
    print(f"Output: {target_root}")
    total_added = 0
    for language_index in range(1, 15):
        filename = f"{language_index:04d}.BNDL"
        source = source_root / filename
        if not source.is_file():
            raise PatchError(f"Missing language bundle: {source}")
        destination = target_root / filename
        language, count, added = patch_language_bundle(source, destination)
        total_added += added
        print(f"[OK] {filename}: language={language} strings={count} added={added} -> {destination}")

    print(f"Done. Patched 14 language bundles; {total_added} string entries added in total.")
    print("The original game files were not changed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except PatchError as exc:
        raise SystemExit(f"[ERROR] {exc}")
