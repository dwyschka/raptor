#!/usr/bin/env python3
"""Wrap a squashfs payload in the uImage header the feeder's fcrc accepts."""
import struct, sys, time, zlib

def wrap(payload_path, out_path, name="app_D4SH-261301", ts=None):
    data = open(payload_path, "rb").read()
    hdr = bytearray(64)
    struct.pack_into(">I", hdr, 0x00, 0x27051956)          # magic
    struct.pack_into(">I", hdr, 0x04, 0)                   # hcrc, filled below
    struct.pack_into(">I", hdr, 0x08, ts or int(time.time()))
    struct.pack_into(">I", hdr, 0x0c, len(data))           # ih_size
    struct.pack_into(">I", hdr, 0x10, 0)                   # ih_load
    struct.pack_into(">I", hdr, 0x14, 0)                   # ih_ep
    struct.pack_into(">I", hdr, 0x18, zlib.crc32(data) & 0xffffffff)  # ih_dcrc
    hdr[0x1c] = 5   # IH_OS_LINUX
    hdr[0x1d] = 5   # IH_ARCH_MIPS
    hdr[0x1e] = 7   # IH_TYPE_FILESYSTEM
    hdr[0x1f] = 0   # IH_COMP_NONE
    hdr[0x20:0x20+len(name)] = name.encode()
    struct.pack_into(">I", hdr, 0x04, zlib.crc32(bytes(hdr)) & 0xffffffff)
    open(out_path, "wb").write(bytes(hdr) + data)
    return len(data) + 64

if __name__ == "__main__":
    n = wrap(sys.argv[1], sys.argv[2], *(sys.argv[3:]))
    print(f"wrote {sys.argv[2]}: {n} bytes")
