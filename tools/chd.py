#!/usr/bin/env python3
"""Read a CHD disc image (version 5, as `chdman createdvd` writes it). Standard library only.

The same reader as src/disc/chd_reader.cpp (what vcs.exe uses), for the build tools: they take a few files off the
disc (the executable), so only the hunks asked for are decoded. Each one is checked against its CRC.

    python tools/chd.py verify <chd>      decode the whole disc and compare its SHA-1 with the CHD's (slow: an hour or
                                          so for a DVD; `chdman verify` does the same in a minute)
"""
import binascii
import collections
import hashlib
import lzma
import struct
import sys
import zlib

MAGIC = b"MComprHD"
# hunk types of the map; 0..3: compressed with codecs[type]
NONE, SELF, PARENT, RLE_SMALL, RLE_LARGE, SELF_0, SELF_1 = 4, 5, 6, 7, 8, 9, 10
_U64 = struct.Struct(">Q").unpack_from


def is_chd(path):
    try:
        with open(path, "rb") as f:
            return f.read(8) == MAGIC
    except OSError:
        return False


def open_image(path):
    """A file object (seek / read) over the disc in `path`: the file itself, or what a .chd holds."""
    return ChdFile(path) if is_chd(path) else open(path, "rb")


class _Bits:
    """Most significant bit first. Reads up to 56 bits at a time (the map has a million entries)."""

    def __init__(self, data):
        self.data = bytes(data) + bytes(16)
        self.pos, self.end = 0, len(data) * 8 + 64

    def peek(self, n):
        pos = self.pos
        if pos > self.end:
            raise ValueError("damaged CHD (a bit stream ends early)")
        return (_U64(self.data, pos >> 3)[0] >> (64 - (pos & 7) - n)) & ((1 << n) - 1)

    def skip(self, n):
        self.pos += n

    def align(self):
        self.pos = (self.pos + 7) & ~7

    def read(self, n):
        value = self.peek(n)
        self.pos += n
        return value

    def signed(self, n):
        value = self.read(n)
        return value - (1 << n) if n and value >> (n - 1) else value


class _Huffman:
    """MAME's canonical Huffman codes."""

    def __init__(self, lengths, max_bits):
        self.max_bits = max_bits
        histogram = [0] * 33
        for length in lengths:
            if length > max_bits:
                raise ValueError("damaged CHD (Huffman code)")
            histogram[length] += 1
        start = 0
        for length in range(32, 0, -1):
            following = (start + histogram[length]) >> 1
            if length != 1 and following * 2 != start + histogram[length]:
                raise ValueError("damaged CHD (Huffman tree)")
            histogram[length] = start
            start = following
        self.table = [0] * (1 << max_bits)
        for symbol, length in enumerate(lengths):
            if length:
                first = histogram[length] << (max_bits - length)
                histogram[length] += 1
                n = 1 << (max_bits - length)
                self.table[first:first + n] = [(symbol << 5) | length] * n

    def decode(self, bits):
        value = self.table[bits.peek(self.max_bits)]
        bits.skip(value & 0x1F)
        return value >> 5


def _tree_rle(bits, codes, max_bits):
    width = 5 if max_bits >= 16 else 4 if max_bits >= 8 else 3
    lengths = []
    while len(lengths) < codes:
        n = bits.read(width)
        if n != 1:
            lengths.append(n)
            continue
        n = bits.read(width)
        if n == 1:
            lengths.append(1)
        else:
            lengths += [n] * min(bits.read(width) + 3, codes - len(lengths))
    return _Huffman(lengths, max_bits)


def _tree_huffman(bits, codes, max_bits):
    small = [0] * 24
    small[0] = bits.read(3)
    start = bits.read(3) + 1
    count = 0
    for i in range(1, 24):
        if i >= start and count != 7:
            count = bits.read(3)
            small[i] = 0 if count == 7 else count
    small = _Huffman(small, 6)
    full_bits = (codes - 9).bit_length()
    lengths, last = [], 0
    while len(lengths) < codes:
        value = small.decode(bits)
        if value:
            last = value - 1
            lengths.append(last)
        else:
            repeat = bits.read(3) + 2
            if repeat == 7 + 2:
                repeat += bits.read(full_bits)
            lengths += [last] * min(repeat, codes - len(lengths))
    return _Huffman(lengths, max_bits)


def _huff(data, size):
    bits = _Bits(data)
    tree = _tree_huffman(bits, 256, 16)
    return bytes(tree.decode(bits) for _ in range(size))


def _lzma(data, size):
    raw = lzma.LZMADecompressor(format=lzma.FORMAT_RAW,
                                filters=[{"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": 1 << 20}])
    return raw.decompress(data, max_length=size)


def _residual(bits, samples, count, order):
    method = bits.read(2)
    if method > 1:
        raise ValueError("damaged CHD (FLAC residual)")
    param_bits = 5 if method else 4
    partition_order = bits.read(4)
    for p in range(1 << partition_order):
        n = (count >> partition_order) - (0 if p else order)
        k = bits.read(param_bits)
        if k == (1 << param_bits) - 1:
            raw = bits.read(5)
            samples += [bits.signed(raw) for _ in range(n)]
            continue
        for _ in range(n):
            q = 0
            while not bits.read(1):
                q += 1
            value = (q << k) | (bits.read(k) if k else 0)
            samples.append((value >> 1) ^ -(value & 1))


def _subframe(bits, count, bps):
    if bits.read(1):
        raise ValueError("damaged CHD (FLAC subframe)")
    kind = bits.read(6)
    wasted = 0
    if bits.read(1):
        wasted = 1
        while not bits.read(1):
            wasted += 1
        bps -= wasted
    if kind == 0:
        samples = [bits.signed(bps)] * count
    elif kind == 1:
        samples = [bits.signed(bps) for _ in range(count)]
    elif 8 <= kind <= 12:
        order = kind - 8
        samples = [bits.signed(bps) for _ in range(order)]
        _residual(bits, samples, count, order)
        fixed = ((), (1,), (2, -1), (3, -3, 1), (4, -6, 4, -1))[order]
        for i in range(order, count):
            samples[i] += sum(c * samples[i - 1 - j] for j, c in enumerate(fixed))
    elif kind >= 32:
        order = kind - 31
        samples = [bits.signed(bps) for _ in range(order)]
        precision = bits.read(4) + 1
        shift = bits.signed(5)
        coefficients = [bits.signed(precision) for _ in range(order)]
        _residual(bits, samples, count, order)
        for i in range(order, count):
            samples[i] += sum(c * samples[i - 1 - j] for j, c in enumerate(coefficients)) >> shift
    else:
        raise ValueError("damaged CHD (FLAC subframe type)")
    return [s << wasted for s in samples] if wasted else samples


def _flac(data, size):
    """FLAC frames without a header (16-bit stereo); the first byte says the samples' byte order."""
    order = {ord("L"): "<", ord("B"): ">"}.get(data[0])
    if not order:
        raise ValueError("damaged CHD (FLAC)")
    bits = _Bits(data[1:])
    out = []
    total = size // 4
    while len(out) < total * 2:
        if bits.read(14) != 0x3FFE:
            raise ValueError("damaged CHD (FLAC frame)")
        bits.read(2)
        block_code, rate_code, channels = bits.read(4), bits.read(4), bits.read(4)
        bits.read(4)
        first = bits.read(8)
        mask = 0x80
        while first & mask and mask > 1:
            if mask != 0x80:
                bits.read(8)
            mask >>= 1
        if block_code == 1:
            block = 192
        elif 2 <= block_code <= 5:
            block = 576 << (block_code - 2)
        elif block_code in (6, 7):
            block = bits.read(8 if block_code == 6 else 16) + 1
        else:
            block = 256 << (block_code - 8)
        if rate_code == 12:
            bits.read(8)
        elif rate_code in (13, 14):
            bits.read(16)
        bits.read(8)
        left = _subframe(bits, block, 17 if channels == 9 else 16)
        right = _subframe(bits, block, 17 if channels in (8, 10) else 16)
        bits.align()
        bits.read(16)
        for l, r in zip(left, right):
            if channels == 8:
                r = l - r
            elif channels == 9:
                l = l + r
            elif channels == 10:
                mid = (l << 1) | (r & 1)
                l, r = (mid + r) >> 1, (mid - r) >> 1
            out += (l & 0xFFFF, r & 0xFFFF)
    return struct.pack("%s%dH" % (order, total * 2), *out[:total * 2])


_CODECS = {
    b"zlib": lambda data, size: zlib.decompressobj(-15).decompress(data, size),
    b"lzma": _lzma,
    b"huff": _huff,
    b"flac": _flac,
}


class ChdFile:
    """seek / read over the disc a CHD holds. ValueError for one that can't be read."""

    def __init__(self, path):
        self.f = open(path, "rb")
        header = self.f.read(124)
        if len(header) < 124 or header[:8] != MAGIC:
            raise ValueError("not a CHD")
        version = struct.unpack_from(">I", header, 12)[0]
        if version != 5:
            raise ValueError("CHD version %d is not supported: recreate it with a current chdman (createdvd)" % version)
        self.codecs = [header[16 + i * 4:20 + i * 4] for i in range(4)]
        self.size, map_offset = struct.unpack_from(">QQ", header, 32)
        self.hunk_bytes, unit_bytes = struct.unpack_from(">II", header, 56)
        self.sha1 = header[64:84]  # of the disc's bytes
        if unit_bytes != 2048:
            raise ValueError("this CHD is not a DVD image (a CD one, from createcd?): make it with chdman createdvd")
        if any(header[104:124]):
            raise ValueError("this CHD needs a parent CHD (a delta image): not supported")
        for codec in self.codecs:
            if any(codec) and codec not in _CODECS:
                raise ValueError("this CHD uses the '%s' compression, which is not supported: make it with chdman "
                                 "createdvd (its default compression)" % codec.decode("ascii", "replace"))
        if not self.hunk_bytes or self.hunk_bytes % 2048 or not self.size:
            raise ValueError("damaged CHD header")
        self.pos = 0
        self.cache = collections.OrderedDict()
        self._read_map(map_offset, (self.size + self.hunk_bytes - 1) // self.hunk_bytes)

    def _read_map(self, map_offset, hunks):
        self.entries = []  # (type, offset, length, crc), made up to the hunk asked for
        self.hunks = hunks
        self.f.seek(map_offset)
        if not any(self.codecs[0]):  # uncompressed: one 32-bit hunk number per hunk
            numbers = struct.unpack(">%dI" % hunks, self.f.read(hunks * 4))
            self.entries = [(NONE, n * self.hunk_bytes, self.hunk_bytes, None) for n in numbers]
            self.bits, self.length_bits, self.offset, self.last_self, self.types = None, 0, 0, 0, b""
            return
        header = self.f.read(16)
        map_bytes = struct.unpack_from(">I", header)[0]
        self.offset = int.from_bytes(header[4:10], "big")
        self.length_bits, self.self_bits = header[12], header[13]
        self.last_self = 0
        self.bits = _Bits(self.f.read(map_bytes))
        tree = _tree_rle(self.bits, 16, 8)
        types = bytearray()
        last = 0
        while len(types) < hunks:
            value = tree.decode(self.bits)
            if value == RLE_SMALL:
                types += bytes((last,)) * (3 + tree.decode(self.bits))
            elif value == RLE_LARGE:
                repeat = 2 + 16 + (tree.decode(self.bits) << 4)
                types += bytes((last,)) * (1 + repeat + tree.decode(self.bits))
            else:
                last = value
                types.append(value)
        self.types = types[:hunks]

    def _entry(self, index):
        entries = self.entries
        if index >= len(entries):
            read, types, append = self.bits.read if self.bits else None, self.types, entries.append
            length_bits, hunk_bytes = self.length_bits, self.hunk_bytes
            offset, last_self = self.offset, self.last_self
            for i in range(len(entries), index + 1):
                kind = types[i]
                if kind == SELF_1:
                    last_self += 1
                    append((SELF, last_self, 0, None))
                elif kind == SELF_0:
                    append((SELF, last_self, 0, None))
                elif kind < 4:
                    value = read(length_bits + 16)
                    length = value >> 16
                    append((kind, offset, length, value & 0xFFFF))
                    offset += length
                elif kind == SELF:
                    last_self = read(self.self_bits)
                    append((SELF, last_self, 0, None))
                elif kind == NONE:
                    append((NONE, offset, hunk_bytes, read(16)))
                    offset += hunk_bytes
                else:
                    raise ValueError("damaged CHD (hunk map)")
            self.offset, self.last_self = offset, last_self
        return entries[index]

    def hunk(self, index):
        data = self.cache.get(index)
        if data is not None:
            self.cache.move_to_end(index)
            return data
        kind, offset, length, crc = self._entry(index)
        if kind == SELF:
            if offset >= index:
                raise ValueError("damaged CHD (hunk map)")
            data = self.hunk(offset)
        elif not any(self.codecs[0]) and not offset:
            data = bytes(self.hunk_bytes)
        else:
            self.f.seek(offset)
            packed = self.f.read(length)
            try:
                data = packed if kind == NONE else _CODECS[self.codecs[kind]](packed, self.hunk_bytes)
            except (lzma.LZMAError, zlib.error, IndexError, KeyError) as e:
                raise ValueError("damaged CHD: hunk %d does not decode (%s)" % (index, e))
            if len(data) != self.hunk_bytes or (crc is not None and binascii.crc_hqx(data, 0xFFFF) != crc):
                raise ValueError("damaged CHD: hunk %d is wrong (chdman verify)" % index)
        self.cache[index] = data
        if len(self.cache) > 1024:
            self.cache.popitem(last=False)
        return data

    def seek(self, pos):
        self.pos = pos

    def read(self, count):
        count = max(0, min(count, self.size - self.pos))
        parts = []
        while count:
            index, at = divmod(self.pos, self.hunk_bytes)
            part = self.hunk(index)[at:at + count]
            parts.append(part)
            self.pos += len(part)
            count -= len(part)
        return b"".join(parts)

    def close(self):
        self.f.close()


def main(argv):
    if len(argv) != 3 or argv[1] != "verify":
        sys.exit(__doc__)
    image = ChdFile(argv[2])
    total = hashlib.sha1()
    done = 0
    while done < image.size:
        block = image.read(1 << 22)
        total.update(block)
        done += len(block)
        print("\r%3d%%" % (done * 100 // image.size), end="", flush=True)
    ok = total.digest() == image.sha1
    print("\nok" if ok else "\nerror: the disc's SHA-1 does not match the CHD's")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main(sys.argv)
