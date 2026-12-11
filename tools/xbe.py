"""Read an Xbox .xbe file's header and print its section table."""

import struct
import sys


def read_u32(data, offset):
    """Read a 4-byte little-endian unsigned integer at a file offset."""
    return struct.unpack_from("<I", data, offset)[0]


def read_cstring(data, offset):
    """Read a zero-terminated ASCII string at a file offset."""
    end = data.index(b"\0", offset)
    return data[offset:end].decode("ascii")

def get_sec_file_position(sec_file_pos, sec_mem_start, address):
    return sec_file_pos + (address - sec_mem_start)

def xor(address, key):
    """XOR (un)scramble a memory address using a hex key"""
    return address ^ key

def main(path):
    data = open(path, "rb").read()

    if data[:4] != b"XBEH":
        sys.exit(f"{path} is not an XBE file (bad magic {data[:4]!r})")

    # The header stores memory addresses, not file positions. The header itself
    # is loaded at `base`, so for anything in the header: file offset = addr - base.
    base = read_u32(data, 0x104)
    section_count = read_u32(data, 0x11C)
    section_table = read_u32(data, 0x120) - base

    # unscramble the secret entry point using retail disc key
    key = 0xA8FC57AB
    scrambled = read_u32(data, 0x128)
    entry_point = xor(scrambled, key)

    # unscramble the kernel import list
    key = 0x5B6D40B6
    scrambled = read_u32(data, 0x158)
    kernel_import_list_address = xor(scrambled, key)
    kernel_import_list_file_pos = None

    print(f"base address: {base:#x}")
    print(f"sections:     {section_count}")
    print(f"entry point:    {entry_point:#x}")
    print(f"kernel import list:    {kernel_import_list_address:#x}\n")
    print(f"{'name':<10} {'mem start':>10} {'mem size':>10} {'file pos':>10} {'file size':>10}")

    for i in range(section_count):
        entry = section_table + i * 56  # each section entry is 56 bytes
        mem_start = read_u32(data, entry + 4)
        mem_size = read_u32(data, entry + 8)
        file_pos = read_u32(data, entry + 12)
        file_size = read_u32(data, entry + 16)
        name = read_cstring(data, read_u32(data, entry + 20) - base)
        print(f"{name:<10} {mem_start:>#10x} {mem_size:>#10x} {file_pos:>#10x} {file_size:>#10x}")

        if mem_start <= entry_point < mem_start + mem_size:
            print(f"entry_point is in {name}")

        if mem_start <= kernel_import_list_address < mem_start + mem_size:
            print(f"the kernel import list is in {name}")
            kernel_import_list_file_pos = get_sec_file_position(mem_start, file_pos, kernel_import_list_address)


if __name__ == "__main__":
    main(sys.argv[1])
