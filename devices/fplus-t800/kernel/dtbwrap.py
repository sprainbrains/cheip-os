#!/usr/bin/env python3
"""Wrap a raw FDT in the MediaTek DTBO table LK expects inside boot.img.

The stock Fplus T800 boot.img dtb field starts with the Android DTBO magic
0xd7b7ab1e, one entry (header 32 bytes + entry 32 bytes), followed by the
base FDT at offset 0x40.  The kernel dtbs_install output is a plain FDT, so
rewrite it in place.

Usage: dtbwrap.py FILE
"""
import struct
import sys


def main() -> int:
    path = sys.argv[1]
    fdt = open(path, "rb").read()
    if fdt[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit(f"{path}: not an FDT")
    if fdt[:4] == b"\xd7\xb7\xab\x1e":
        raise SystemExit(f"{path}: already a DTBO image")
    header_size = 0x20
    entry_size = 0x20
    entries_offset = header_size
    page_size = 0x800            # boot page size of the T800
    total = header_size + entry_size + len(fdt)
    out = struct.pack(
        ">8I",
        0xD7B7AB1E,           # dt_table_header.magic
        total,                # total_size
        header_size,          # header_size
        entry_size,           # dt_entry_size
        1,                    # dt_entry_count
        entries_offset,       # dt_entries_offset
        page_size,            # page_size
        0,                    # version
    )
    out += struct.pack(
        ">8I",
        len(fdt),             # dt_size
        0x40,                 # dt_offset
        0,                    # id
        0,                    # rev
        0, 0, 0, 0,           # custom[4]
    )
    out += fdt
    with open(path, "wb") as f:
        f.write(out)
    print(f"{path}: wrapped {len(fdt)}-byte FDT into {len(out)}-byte DTBO")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
