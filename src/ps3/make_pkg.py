"""Packs a folder into an installable PS3 package, byte for byte what the SDK's pkg.exe followed by
package_finalize.exe writes, with 64-bit sizes and offsets: pkg.exe seeks with 32-bit offsets and stops
writing past 2 GB, and keeps the package size's low 32 bits only.

    python make_pkg.py <content id> <folder> <out.pkg>

The folder holds what installs to /dev_hdd0/game/<title id>: PARAM.SFO, ICON0.PNG, USRDIR/...
Needs the cryptography package (pip install cryptography).
"""
import hashlib
from pathlib import Path
import struct
import sys

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

DATA_OFFSET = 0x140
TRAILER = 0x60
ENTRY_SIZE = 0x20
FLAG_FILE = 0x80000003
FLAG_NPDRM_SELF = 0x80000001
FLAG_DIRECTORY = 0x80000004
EBOOT = "USRDIR/EBOOT.BIN"
RETAIL_AES_KEY = bytes.fromhex("2E7B71D7C9C9A14EA3221F188828B8F8")
CHUNK = 16 * 1024 * 1024


def align16(n):
    return (n + 15) & ~15


def walk(root):
    """(name in the package, path on disk, is directory), each directory before what it holds, names in
    NTFS's order (case ignored), as pkg.exe walks them."""
    result = []

    def visit(directory):
        for path in sorted(directory.iterdir(), key=lambda p: p.name.upper()):
            result.append((path.relative_to(root).as_posix(), path, path.is_dir()))
            if path.is_dir():
                visit(path)
    visit(root)
    return result


def declared_size(name, size):
    """The size an entry declares. The title's EBOOT.BIN is marked an NPDRM SELF, its size rounded as
    pkg.exe rounds it (never below the file's own: the rest is zero)."""
    return ((size + 0xF) & ~0x3F) + 0x30 if name == EBOOT else size


def debug_key(digest, counter=0):
    """The debug packages' key: the QA digest's halves twice each, then a 64-bit block counter."""
    return digest[:8] * 2 + digest[8:] * 2 + bytes(0x18) + counter.to_bytes(8, "big")


def debug_crypt(digest, data):
    """pkg.exe's own cipher for the header's digest blocks: SHA-1 of the key per 16 bytes, counter + 1."""
    out = bytearray()
    for block, start in enumerate(range(0, len(data), 16)):
        stream = hashlib.sha1(debug_key(digest, block)).digest()
        out += bytes(a ^ b for a, b in zip(stream, data[start:start + 16]))
    return bytes(out)


def read_chunks(path):
    with open(path, "rb") as f:
        while chunk := f.read(CHUNK):
            yield chunk


def pack(content_id, root, out_path):
    entries = walk(root)
    sizes = [0 if is_dir else declared_size(name, path.stat().st_size) for name, path, is_dir in entries]

    # The data block: the entry table, the names (each padded to 16), then each file's bytes (padded to 16).
    names = [name.encode("utf-8") for name, _, _ in entries]
    name_offsets, offset = [], ENTRY_SIZE * len(entries)
    for name in names:
        name_offsets.append(offset)
        offset += align16(len(name))
    data_offsets = []
    for size in sizes:
        data_offsets.append(offset)
        offset = align16(offset + size)
    data_size = offset
    flags = [FLAG_DIRECTORY if is_dir else FLAG_NPDRM_SELF if name == EBOOT else FLAG_FILE
             for name, _, is_dir in entries]
    table = b"".join(struct.pack(">IIQQII", name_offsets[i], len(names[i]), data_offsets[i], sizes[i], flags[i], 0)
                     for i in range(len(entries)))
    descriptors = table + b"".join(name.ljust(align16(len(name)), b"\0") for name in names)

    package_size = DATA_OFFSET + data_size + TRAILER
    header = bytearray(struct.pack(">IHHIIIIQQQ", 0x7F504B47, 0, 1, 0xC0, 5, 0x80, len(entries), package_size,
                                   DATA_OFFSET, data_size))
    header += content_id.encode("ascii")[:0x30].ljust(0x30, b"\0")

    # QA digest: every file's bytes, the header's sizes, 0x50 zero bytes (its digest fields), the descriptors.
    qa = hashlib.sha1()
    for _, path, is_dir in entries:
        if not is_dir:
            for chunk in read_chunks(path):
                qa.update(chunk)
    qa.update(bytes(header[:0x30]))
    qa.update(bytes(0x50))
    qa.update(descriptors)
    qa_digest = qa.digest()[:16]
    klicensee = hashlib.sha1(debug_key(qa_digest, 0xFFFFFFFFFFFFFFFF)).digest()[:16]
    header += qa_digest + klicensee

    meta = struct.pack(">IIIIIIIIIIIIII", 1, 4, 3, 2, 4, 5, 3, 4, 0xE, 4, 8, data_size >> 32, data_size & 0xFFFFFFFF,
                       5) + struct.pack(">IHH", 4, 0x1061, 0)
    header_sha = hashlib.sha1(bytes(header)).digest()[3:19]
    meta_sha = hashlib.sha1(meta).digest()[3:19]
    meta_pad = debug_crypt(meta_sha, bytes(0x30))
    header_pad = debug_crypt(header_sha, meta_pad)
    header[4] = 0x80   # package_finalize: a retail package, its data under the retail AES key

    whole = hashlib.sha1()
    aes = Cipher(algorithms.AES(RETAIL_AES_KEY), modes.CTR(klicensee)).encryptor()
    with open(out_path, "wb") as out:
        def emit(data):
            whole.update(data)
            out.write(data)
        emit(bytes(header) + header_sha + header_pad + meta + meta_sha + meta_pad)
        emit(aes.update(descriptors))
        for (_, path, is_dir), size in zip(entries, sizes):
            if is_dir:
                continue
            written = 0
            for chunk in read_chunks(path):
                emit(aes.update(chunk))
                written += len(chunk)
            if align16(size) != written:
                emit(aes.update(bytes(align16(size) - written)))
        emit(bytes(TRAILER - 0x20))
        out.write(whole.digest() + bytes(0x20 - 20))
    return package_size


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    content_id, folder, out_path = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
    if len(content_id) != 36:
        sys.exit(f"content id must be 36 characters (UP0001-ABCD12345_00-0000000000000000): {content_id}")
    size = pack(content_id, folder, out_path)
    print(f"Package: {out_path} ({size / (1024 * 1024):.0f} MB)")


if __name__ == "__main__":
    main()
