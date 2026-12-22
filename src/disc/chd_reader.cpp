// See chd_reader.h. The layout follows MAME's chd.cpp / huffman.cpp; LZMA follows the LZMA specification, deflate is
// RFC 1951, FLAC is RFC 9639.
#include "chd_reader.h"

#include <thread>
#include <atomic>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace vcs
{
    namespace
    {
        constexpr uint32_t tag(char a, char b, char c, char d)
        {
            return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) | (uint32_t(uint8_t(c)) << 8) | uint8_t(d);
        }
        constexpr uint32_t kZlib = tag('z', 'l', 'i', 'b'), kLzma = tag('l', 'z', 'm', 'a'), kHuff = tag('h', 'u', 'f', 'f'),
                           kFlac = tag('f', 'l', 'a', 'c');
        enum : uint8_t // hunk types of the map (0..3: compressed with codecs[type])
        {
            kNone = 4, kSelf = 5, kParent = 6, kRleSmall = 7, kRleLarge = 8, kSelf0 = 9, kSelf1 = 10, kParentSelf = 11,
            kParent0 = 12, kParent1 = 13
        };
        constexpr size_t kCacheHunks = 2048;
        constexpr size_t kDecodeThreads = 4;

        uint64_t be(const uint8_t *p, int bytes)
        {
            uint64_t v = 0;
            for (int i = 0; i < bytes; ++i)
                v = (v << 8) | p[i];
            return v;
        }

        uint16_t crc16(const uint8_t *p, size_t n) // CCITT, as the CHD map and hunks use it
        {
            static const std::array<uint16_t, 256> table = [] {
                std::array<uint16_t, 256> t{};
                for (int i = 0; i < 256; ++i)
                {
                    uint16_t c = static_cast<uint16_t>(i << 8);
                    for (int k = 0; k < 8; ++k)
                        c = static_cast<uint16_t>((c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1);
                    t[i] = c;
                }
                return t;
            }();
            uint16_t crc = 0xFFFF;
            while (n--)
                crc = static_cast<uint16_t>((crc << 8) ^ table[(crc >> 8) ^ *p++]);
            return crc;
        }

        // Bits most significant first (the map, the Huffman hunks, FLAC).
        struct MsbBits
        {
            const uint8_t *p, *end;
            uint64_t acc = 0;
            int count = 0;
            size_t padded = 0; // zero bytes made up past the end: more than a little means bad data
            MsbBits(const uint8_t *data, size_t size) : p(data), end(data + size) {}
            uint32_t peek(int n)
            {
                while (count < n)
                {
                    uint8_t b = 0;
                    if (p < end)
                        b = *p++;
                    else
                        ++padded;
                    acc |= uint64_t(b) << (56 - count);
                    count += 8;
                }
                return n ? static_cast<uint32_t>(acc >> (64 - n)) : 0;
            }
            void skip(int n)
            {
                peek(n);
                acc <<= n;
                count -= n;
            }
            uint32_t read(int n)
            {
                const uint32_t v = peek(n);
                skip(n);
                return v;
            }
            bool overrun() const { return padded > 16; }
        };

        // ---- MAME's canonical Huffman codes --------------------------------------------------------------------------
        struct Huffman
        {
            std::vector<uint8_t> length;
            std::vector<uint32_t> lookup; // (symbol << 5) | bits
            int maxBits;
            Huffman(int codes, int bits) : length(codes, 0), lookup(size_t(1) << bits, 0), maxBits(bits) {}

            bool build()
            {
                uint32_t histogram[33] = {};
                for (uint8_t l : length)
                {
                    if (l > maxBits)
                        return false;
                    ++histogram[l];
                }
                uint32_t start = 0;
                for (int len = 32; len > 0; --len)
                {
                    const uint32_t next = (start + histogram[len]) >> 1;
                    if (len != 1 && next * 2 != start + histogram[len])
                        return false;
                    histogram[len] = start;
                    start = next;
                }
                for (size_t code = 0; code < length.size(); ++code)
                {
                    const int l = length[code];
                    if (!l)
                        continue;
                    const uint32_t first = histogram[l]++ << (maxBits - l);
                    const uint32_t n = 1u << (maxBits - l);
                    if (first + n > lookup.size())
                        return false;
                    std::fill_n(lookup.begin() + first, n, static_cast<uint32_t>((code << 5) | l));
                }
                return true;
            }

            int decode(MsbBits &bits) const
            {
                const uint32_t v = lookup[bits.peek(maxBits)];
                bits.skip(static_cast<int>(v & 0x1F));
                return static_cast<int>(v >> 5);
            }

            bool importRle(MsbBits &bits) // the map's tree
            {
                const int width = maxBits >= 16 ? 5 : maxBits >= 8 ? 4 : 3;
                size_t node = 0;
                while (node < length.size() && !bits.overrun())
                {
                    int n = static_cast<int>(bits.read(width));
                    if (n != 1)
                        length[node++] = static_cast<uint8_t>(n);
                    else if ((n = static_cast<int>(bits.read(width))) == 1)
                        length[node++] = 1;
                    else
                    {
                        int repeat = static_cast<int>(bits.read(width)) + 3;
                        while (repeat-- && node < length.size())
                            length[node++] = static_cast<uint8_t>(n);
                    }
                }
                return node == length.size() && build();
            }

            bool importHuffman(MsbBits &bits) // a hunk's tree, itself coded with a small one
            {
                Huffman small(24, 6);
                small.length[0] = static_cast<uint8_t>(bits.read(3));
                const int start = static_cast<int>(bits.read(3)) + 1;
                int count = 0;
                for (int i = 1; i < 24; ++i)
                {
                    if (i >= start && count != 7)
                    {
                        count = static_cast<int>(bits.read(3));
                        small.length[i] = static_cast<uint8_t>(count == 7 ? 0 : count);
                    }
                }
                if (!small.build())
                    return false;
                int fullBits = 0;
                for (size_t t = length.size() - 9; t; t >>= 1)
                    ++fullBits;
                uint8_t last = 0;
                for (size_t code = 0; code < length.size() && !bits.overrun();)
                {
                    const int v = small.decode(bits);
                    if (v != 0)
                        length[code++] = last = static_cast<uint8_t>(v - 1);
                    else
                    {
                        int repeat = static_cast<int>(bits.read(3)) + 2;
                        if (repeat == 7 + 2)
                            repeat += static_cast<int>(bits.read(fullBits));
                        for (; repeat && code < length.size(); --repeat)
                            length[code++] = last;
                    }
                }
                return build();
            }
        };

        bool huffmanDecompress(const uint8_t *in, size_t inSize, uint8_t *out, size_t outSize)
        {
            MsbBits bits(in, inSize);
            Huffman tree(256, 16);
            if (!tree.importHuffman(bits))
                return false;
            for (size_t i = 0; i < outSize; ++i)
                out[i] = static_cast<uint8_t>(tree.decode(bits));
            return !bits.overrun();
        }

        // ---- deflate (raw, no zlib header) ----------------------------------------------------------------------------
        struct LsbBits
        {
            const uint8_t *p, *end;
            uint32_t acc = 0;
            int count = 0;
            size_t padded = 0;
            LsbBits(const uint8_t *data, size_t size) : p(data), end(data + size) {}
            uint32_t read(int n)
            {
                while (count < n)
                {
                    uint32_t b = 0;
                    if (p < end)
                        b = *p++;
                    else
                        ++padded;
                    acc |= b << count;
                    count += 8;
                }
                const uint32_t v = acc & ((1u << n) - 1);
                acc >>= n;
                count -= n;
                return v;
            }
        };

        struct DeflateTree
        {
            uint16_t count[16] = {};
            uint16_t symbol[288] = {};
            void build(const uint8_t *lengths, int n)
            {
                std::memset(count, 0, sizeof(count));
                for (int i = 0; i < n; ++i)
                    ++count[lengths[i]];
                count[0] = 0;
                uint16_t next[16] = {};
                for (int i = 1; i < 16; ++i)
                    next[i] = static_cast<uint16_t>(next[i - 1] + count[i - 1]);
                for (int i = 0; i < n; ++i)
                    if (lengths[i])
                        symbol[next[lengths[i]]++] = static_cast<uint16_t>(i);
            }
            int decode(LsbBits &bits) const
            {
                int code = 0, first = 0, index = 0;
                for (int len = 1; len < 16; ++len)
                {
                    code |= static_cast<int>(bits.read(1));
                    const int n = count[len];
                    if (code - first < n)
                        return symbol[index + code - first];
                    index += n;
                    first = (first + n) << 1;
                    code <<= 1;
                }
                return -1;
            }
        };

        bool inflateRaw(const uint8_t *in, size_t inSize, uint8_t *out, size_t outSize)
        {
            static constexpr uint16_t lengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
            static constexpr uint8_t lengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
            static constexpr uint16_t distBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,    25,
                                                      33,   49,   65,   97,   129,  193,   257,   385,   513,   769,
                                                      1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
            static constexpr uint8_t distExtra[30] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,  4,  4,  5,  5,  6,
                                                      6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
            static constexpr uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

            LsbBits bits(in, inSize);
            size_t at = 0;
            for (bool last = false; !last;)
            {
                last = bits.read(1) != 0;
                const uint32_t type = bits.read(2);
                if (type == 0)
                {
                    bits.read(bits.count & 7);
                    const uint32_t len = bits.read(16);
                    bits.read(16);
                    if (at + len > outSize)
                        return false;
                    for (uint32_t i = 0; i < len; ++i)
                        out[at++] = static_cast<uint8_t>(bits.read(8));
                }
                else if (type == 1 || type == 2)
                {
                    uint8_t lengths[320] = {};
                    DeflateTree literal, distance;
                    if (type == 1)
                    {
                        for (int i = 0; i < 288; ++i)
                            lengths[i] = static_cast<uint8_t>(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
                        literal.build(lengths, 288);
                        std::fill_n(lengths, 30, uint8_t(5));
                        distance.build(lengths, 30);
                    }
                    else
                    {
                        const int literals = static_cast<int>(bits.read(5)) + 257;
                        const int distances = static_cast<int>(bits.read(5)) + 1;
                        const int codes = static_cast<int>(bits.read(4)) + 4;
                        uint8_t codeLengths[19] = {};
                        for (int i = 0; i < codes; ++i)
                            codeLengths[order[i]] = static_cast<uint8_t>(bits.read(3));
                        DeflateTree meta;
                        meta.build(codeLengths, 19);
                        for (int i = 0; i < literals + distances;)
                        {
                            const int s = meta.decode(bits);
                            if (s < 0)
                                return false;
                            if (s < 16)
                            {
                                lengths[i++] = static_cast<uint8_t>(s);
                                continue;
                            }
                            uint8_t value = 0;
                            int repeat = 0;
                            if (s == 16)
                            {
                                if (i == 0)
                                    return false;
                                value = lengths[i - 1];
                                repeat = 3 + static_cast<int>(bits.read(2));
                            }
                            else
                                repeat = s == 17 ? 3 + static_cast<int>(bits.read(3)) : 11 + static_cast<int>(bits.read(7));
                            if (i + repeat > literals + distances)
                                return false;
                            while (repeat--)
                                lengths[i++] = value;
                        }
                        literal.build(lengths, literals);
                        distance.build(lengths + literals, distances);
                    }
                    for (;;)
                    {
                        const int s = literal.decode(bits);
                        if (s < 0 || bits.padded > 8)
                            return false;
                        if (s < 256)
                        {
                            if (at >= outSize)
                                return false;
                            out[at++] = static_cast<uint8_t>(s);
                            continue;
                        }
                        if (s == 256)
                            break;
                        if (s > 285)
                            return false;
                        const size_t len = lengthBase[s - 257] + bits.read(lengthExtra[s - 257]);
                        const int d = distance.decode(bits);
                        if (d < 0 || d > 29)
                            return false;
                        const size_t dist = distBase[d] + bits.read(distExtra[d]);
                        if (dist > at || at + len > outSize)
                            return false;
                        for (size_t i = 0; i < len; ++i, ++at)
                            out[at] = out[at - dist];
                    }
                }
                else
                    return false;
            }
            return at == outSize;
        }

        // ---- LZMA (no header, no end marker; lc = 3, lp = 0, pb = 2, as chdman writes) --------------------------------
        struct RangeDecoder
        {
            const uint8_t *p, *end;
            uint32_t range = 0xFFFFFFFFu, code = 0;
            RangeDecoder(const uint8_t *data, size_t size) : p(data), end(data + size)
            {
                for (int i = 0; i < 5; ++i)
                    code = (code << 8) | next();
            }
            uint8_t next() { return p < end ? *p++ : 0; }
            void normalize()
            {
                if (range < (1u << 24))
                {
                    range <<= 8;
                    code = (code << 8) | next();
                }
            }
            uint32_t bit(uint16_t &prob)
            {
                const uint32_t bound = (range >> 11) * prob;
                uint32_t result;
                if (code < bound)
                {
                    prob = static_cast<uint16_t>(prob + ((2048 - prob) >> 5));
                    range = bound;
                    result = 0;
                }
                else
                {
                    prob = static_cast<uint16_t>(prob - (prob >> 5));
                    code -= bound;
                    range -= bound;
                    result = 1;
                }
                normalize();
                return result;
            }
            uint32_t direct(int n)
            {
                uint32_t result = 0;
                while (n--)
                {
                    range >>= 1;
                    code -= range;
                    const uint32_t t = 0u - (code >> 31);
                    code += range & t;
                    normalize();
                    result = (result << 1) + (t + 1);
                }
                return result;
            }
            uint32_t tree(uint16_t *probs, int bits)
            {
                uint32_t m = 1;
                for (int i = 0; i < bits; ++i)
                    m = (m << 1) + bit(probs[m]);
                return m - (1u << bits);
            }
            uint32_t reverse(uint16_t *probs, int bits)
            {
                uint32_t m = 1, symbol = 0;
                for (int i = 0; i < bits; ++i)
                {
                    const uint32_t b = bit(probs[m]);
                    m = (m << 1) + b;
                    symbol |= b << i;
                }
                return symbol;
            }
        };

        struct LengthCoder
        {
            uint16_t choice, choice2, low[4][8], mid[4][8], high[256];
            uint32_t decode(RangeDecoder &rc, uint32_t posState)
            {
                if (!rc.bit(choice))
                    return rc.tree(low[posState], 3);
                if (!rc.bit(choice2))
                    return 8 + rc.tree(mid[posState], 3);
                return 16 + rc.tree(high, 8);
            }
        };

        struct LzmaModel // every member a probability (uint16_t), so the whole of it is set to the middle at once
        {
            uint16_t literal[8][0x300];
            uint16_t isMatch[12][16], isRep[12], isRepG0[12], isRepG1[12], isRepG2[12], isRep0Long[12][16];
            uint16_t slot[4][64], special[115], align[16];
            LengthCoder match, rep;
        };

        bool lzmaDecompress(const uint8_t *in, size_t inSize, uint8_t *out, size_t outSize)
        {
            static_assert(sizeof(LzmaModel) % sizeof(uint16_t) == 0);
            LzmaModel model;
            uint16_t *probs = reinterpret_cast<uint16_t *>(&model);
            std::fill_n(probs, sizeof(model) / sizeof(uint16_t), uint16_t(1024));
            RangeDecoder rc(in, inSize);
            uint32_t state = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
            size_t at = 0;
            while (at < outSize)
            {
                const uint32_t posState = static_cast<uint32_t>(at) & 3;
                if (!rc.bit(model.isMatch[state][posState]))
                {
                    const uint8_t previous = at ? out[at - 1] : 0;
                    uint16_t *lit = model.literal[previous >> 5];
                    uint32_t symbol = 1;
                    if (state >= 7)
                    {
                        if (rep0 >= at)
                            return false;
                        uint32_t matchByte = out[at - rep0 - 1];
                        do
                        {
                            const uint32_t matchBit = (matchByte >> 7) & 1;
                            matchByte <<= 1;
                            const uint32_t b = rc.bit(lit[((1 + matchBit) << 8) + symbol]);
                            symbol = (symbol << 1) | b;
                            if (matchBit != b)
                                break;
                        } while (symbol < 0x100);
                    }
                    while (symbol < 0x100)
                        symbol = (symbol << 1) | rc.bit(lit[symbol]);
                    out[at++] = static_cast<uint8_t>(symbol);
                    state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                    continue;
                }
                uint32_t len = 0;
                if (rc.bit(model.isRep[state]))
                {
                    if (!at)
                        return false;
                    if (!rc.bit(model.isRepG0[state]))
                    {
                        if (!rc.bit(model.isRep0Long[state][posState]))
                        {
                            state = state < 7 ? 9 : 11;
                            if (rep0 >= at)
                                return false;
                            out[at] = out[at - rep0 - 1];
                            ++at;
                            continue;
                        }
                    }
                    else
                    {
                        uint32_t distance;
                        if (!rc.bit(model.isRepG1[state]))
                            distance = rep1;
                        else
                        {
                            if (!rc.bit(model.isRepG2[state]))
                                distance = rep2;
                            else
                            {
                                distance = rep3;
                                rep3 = rep2;
                            }
                            rep2 = rep1;
                        }
                        rep1 = rep0;
                        rep0 = distance;
                    }
                    len = model.rep.decode(rc, posState);
                    state = state < 7 ? 8 : 11;
                }
                else
                {
                    rep3 = rep2;
                    rep2 = rep1;
                    rep1 = rep0;
                    len = model.match.decode(rc, posState);
                    state = state < 7 ? 7 : 10;
                    const uint32_t slot = rc.tree(model.slot[std::min<uint32_t>(len, 3)], 6);
                    if (slot < 4)
                        rep0 = slot;
                    else
                    {
                        const int directBits = static_cast<int>(slot >> 1) - 1;
                        rep0 = (2 | (slot & 1)) << directBits;
                        if (slot < 14)
                            rep0 += rc.reverse(model.special + rep0 - slot, directBits);
                        else
                        {
                            rep0 += rc.direct(directBits - 4) << 4;
                            rep0 += rc.reverse(model.align, 4);
                        }
                    }
                }
                len += 2;
                if (rep0 >= at || at + len > outSize)
                    return false;
                for (uint32_t i = 0; i < len; ++i, ++at)
                    out[at] = out[at - rep0 - 1];
            }
            return true;
        }

        // ---- FLAC (frames only, 16-bit stereo; the first byte says the samples' byte order) ---------------------------
        int32_t signedBits(MsbBits &bits, int n)
        {
            if (n <= 0)
                return 0;
            uint32_t v = n > 24 ? (bits.read(n - 16) << 16) : 0;
            v |= bits.read(n > 24 ? 16 : n);
            return static_cast<int32_t>(v << (32 - n)) >> (32 - n);
        }

        bool flacResidual(MsbBits &bits, int32_t *samples, int count, int order)
        {
            const uint32_t method = bits.read(2);
            if (method > 1)
                return false;
            const int paramBits = method ? 5 : 4;
            const int partitionOrder = static_cast<int>(bits.read(4));
            const int partitions = 1 << partitionOrder;
            int i = order;
            for (int p = 0; p < partitions; ++p)
            {
                const int n = (count >> partitionOrder) - (p ? 0 : order);
                if (n < 0 || i + n > count)
                    return false;
                const uint32_t k = bits.read(paramBits);
                if (k == (1u << paramBits) - 1)
                {
                    const int raw = static_cast<int>(bits.read(5));
                    for (int j = 0; j < n; ++j)
                        samples[i++] = signedBits(bits, raw);
                    continue;
                }
                for (int j = 0; j < n; ++j)
                {
                    uint32_t q = 0;
                    while (!bits.read(1))
                    {
                        if (++q > 0x100000 || bits.overrun())
                            return false;
                    }
                    const uint32_t v = (q << k) | (k ? bits.read(static_cast<int>(k)) : 0);
                    samples[i++] = static_cast<int32_t>(v >> 1) ^ -static_cast<int32_t>(v & 1);
                }
            }
            return i == count;
        }

        bool flacSubframe(MsbBits &bits, int32_t *samples, int count, int bps)
        {
            if (bits.read(1))
                return false;
            const uint32_t type = bits.read(6);
            int wasted = 0;
            if (bits.read(1))
            {
                wasted = 1;
                while (!bits.read(1) && wasted < bps)
                    ++wasted;
                bps -= wasted;
            }
            if (bps <= 0)
                return false;
            if (type == 0)
                std::fill_n(samples, count, signedBits(bits, bps));
            else if (type == 1)
                for (int i = 0; i < count; ++i)
                    samples[i] = signedBits(bits, bps);
            else if (type >= 8 && type <= 12)
            {
                const int order = static_cast<int>(type) - 8;
                if (order > count)
                    return false;
                for (int i = 0; i < order; ++i)
                    samples[i] = signedBits(bits, bps);
                if (!flacResidual(bits, samples, count, order))
                    return false;
                static constexpr int fixed[5][4] = {{}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
                for (int i = order; i < count; ++i)
                {
                    int64_t sum = 0;
                    for (int j = 0; j < order; ++j)
                        sum += int64_t(fixed[order][j]) * samples[i - 1 - j];
                    samples[i] = static_cast<int32_t>(samples[i] + sum);
                }
            }
            else if (type >= 32)
            {
                const int order = static_cast<int>(type) - 31;
                if (order > count)
                    return false;
                for (int i = 0; i < order; ++i)
                    samples[i] = signedBits(bits, bps);
                const int precision = static_cast<int>(bits.read(4)) + 1;
                const int shift = signedBits(bits, 5);
                if (precision == 16 || shift < 0)
                    return false;
                int32_t coefficient[32];
                for (int i = 0; i < order; ++i)
                    coefficient[i] = signedBits(bits, precision);
                if (!flacResidual(bits, samples, count, order))
                    return false;
                for (int i = order; i < count; ++i)
                {
                    int64_t sum = 0;
                    for (int j = 0; j < order; ++j)
                        sum += int64_t(coefficient[j]) * samples[i - 1 - j];
                    samples[i] = static_cast<int32_t>(samples[i] + (sum >> shift));
                }
            }
            else
                return false;
            if (wasted)
                for (int i = 0; i < count; ++i)
                    samples[i] = static_cast<int32_t>(static_cast<uint32_t>(samples[i]) << wasted);
            return true;
        }

        bool flacDecompress(const uint8_t *in, size_t inSize, uint8_t *out, size_t outSize)
        {
            if (inSize < 1 || (in[0] != 'L' && in[0] != 'B'))
                return false;
            const bool bigEndian = in[0] == 'B';
            MsbBits bits(in + 1, inSize - 1);
            const size_t total = outSize / 4; // stereo 16-bit frames
            std::vector<int32_t> left, right;
            size_t done = 0;
            while (done < total)
            {
                if (bits.read(14) != 0x3FFE || bits.overrun())
                    return false;
                bits.read(2);
                const uint32_t blockCode = bits.read(4), rateCode = bits.read(4), channels = bits.read(4);
                bits.read(4); // sample size (16 here), reserved
                const uint32_t first = bits.read(8); // the frame number, coded like UTF-8
                for (uint32_t mask = 0x80; (first & mask) && mask > 1; mask >>= 1)
                    if (mask != 0x80)
                        bits.read(8);
                int block = 0;
                if (blockCode == 1)
                    block = 192;
                else if (blockCode >= 2 && blockCode <= 5)
                    block = 576 << (blockCode - 2);
                else if (blockCode == 6)
                    block = static_cast<int>(bits.read(8)) + 1;
                else if (blockCode == 7)
                    block = static_cast<int>(bits.read(16)) + 1;
                else if (blockCode >= 8)
                    block = 256 << (blockCode - 8);
                if (rateCode == 12)
                    bits.read(8);
                else if (rateCode == 13 || rateCode == 14)
                    bits.read(16);
                bits.read(8); // CRC-8 (the hunk's CRC-16 covers the data)
                if (block <= 0 || (channels != 1 && channels != 8 && channels != 9 && channels != 10))
                    return false;
                left.assign(block, 0);
                right.assign(block, 0);
                if (!flacSubframe(bits, left.data(), block, channels == 9 ? 17 : 16) ||
                    !flacSubframe(bits, right.data(), block, channels == 8 || channels == 10 ? 17 : 16))
                    return false;
                bits.skip(bits.count & 7);
                bits.read(16); // CRC-16
                for (int i = 0; i < block && done < total; ++i, ++done)
                {
                    int32_t l = left[i], r = right[i];
                    if (channels == 8)
                        r = l - r;
                    else if (channels == 9)
                        l = l + r;
                    else if (channels == 10)
                    {
                        const int32_t mid = static_cast<int32_t>((static_cast<uint32_t>(l) << 1) | (r & 1));
                        l = (mid + r) >> 1;
                        r = (mid - r) >> 1;
                    }
                    const int32_t pair[2] = {l, r};
                    for (int c = 0; c < 2; ++c)
                    {
                        uint8_t *d = out + done * 4 + c * 2;
                        d[bigEndian ? 0 : 1] = static_cast<uint8_t>(pair[c] >> 8);
                        d[bigEndian ? 1 : 0] = static_cast<uint8_t>(pair[c]);
                    }
                }
            }
            return true;
        }
    }

    bool ChdReader::isChd(const uint8_t *file, uint64_t size)
    {
        return size >= 124 && std::memcmp(file, "MComprHD", 8) == 0;
    }

    bool ChdReader::open(const uint8_t *file, uint64_t size, std::string &error)
    {
        m_file = file;
        m_fileSize = size;
        m_map.clear();
        m_cache.clear();
        m_cached.clear();
        if (!isChd(file, size))
        {
            error = "not a CHD";
            return false;
        }
        const uint32_t version = static_cast<uint32_t>(be(file + 12, 4));
        if (version != 5)
        {
            error = "CHD version " + std::to_string(version) + " is not supported: recreate it with a current chdman (createdvd)";
            return false;
        }
        for (int i = 0; i < 4; ++i)
            m_codecs[i] = static_cast<uint32_t>(be(file + 16 + i * 4, 4));
        m_logical = be(file + 32, 8);
        const uint64_t mapOffset = be(file + 40, 8);
        m_hunkBytes = static_cast<uint32_t>(be(file + 56, 4));
        const uint32_t unitBytes = static_cast<uint32_t>(be(file + 60, 4));
        if (unitBytes != 2048)
        {
            error = "this CHD is not a DVD image (a CD one, from createcd?): make it with chdman createdvd";
            return false;
        }
        for (int i = 0; i < 20; ++i)
            if (file[104 + i])
            {
                error = "this CHD needs a parent CHD (a delta image): not supported";
                return false;
            }
        if (!m_hunkBytes || m_hunkBytes % 2048 || m_hunkBytes > (1u << 20) || !m_logical || m_logical > (1ull << 36))
        {
            error = "damaged CHD header";
            return false;
        }
        for (uint32_t codec : m_codecs)
            if (codec && codec != kZlib && codec != kLzma && codec != kHuff && codec != kFlac)
            {
                const char name[5] = {char(codec >> 24), char(codec >> 16), char(codec >> 8), char(codec), 0};
                error = std::string("this CHD uses the '") + name +
                        "' compression, which is not supported: make it with chdman createdvd (its default compression)";
                return false;
            }
        return readMap(mapOffset, error);
    }

    bool ChdReader::readMap(uint64_t mapOffset, std::string &error)
    {
        const uint32_t hunks = static_cast<uint32_t>((m_logical + m_hunkBytes - 1) / m_hunkBytes);
        const auto fail = [&] {
            error = "damaged CHD (hunk map)";
            return false;
        };
        m_map.resize(hunks);
        if (!m_codecs[0]) // an uncompressed CHD: one 32-bit hunk number in the file per hunk
        {
            if (mapOffset > m_fileSize || uint64_t(hunks) * 4 > m_fileSize - mapOffset)
                return fail();
            for (uint32_t i = 0; i < hunks; ++i)
                m_map[i] = {be(m_file + mapOffset + i * 4ull, 4) * m_hunkBytes, m_hunkBytes, 0, kNone};
            return true;
        }
        if (mapOffset > m_fileSize || m_fileSize - mapOffset < 16)
            return fail();
        const uint8_t *header = m_file + mapOffset;
        const uint64_t mapBytes = be(header, 4);
        const uint64_t firstOffset = be(header + 4, 6);
        const uint16_t mapCrc = static_cast<uint16_t>(be(header + 10, 2));
        const int lengthBits = header[12], selfBits = header[13], parentBits = header[14];
        if (mapBytes > m_fileSize - mapOffset - 16 || lengthBits > 32 || selfBits > 32 || parentBits > 32)
            return fail();

        MsbBits bits(header + 16, static_cast<size_t>(mapBytes));
        Huffman tree(16, 8);
        if (!tree.importRle(bits))
            return fail();
        uint8_t last = 0;
        int repeat = 0;
        for (Hunk &h : m_map)
        {
            if (repeat > 0)
            {
                h.type = last;
                --repeat;
                continue;
            }
            const int v = tree.decode(bits);
            if (v == kRleSmall)
            {
                h.type = last;
                repeat = 2 + tree.decode(bits);
            }
            else if (v == kRleLarge)
            {
                h.type = last;
                repeat = 2 + 16 + (tree.decode(bits) << 4);
                repeat += tree.decode(bits);
            }
            else
                h.type = last = static_cast<uint8_t>(v);
        }

        const auto wide = [&bits](int n) {
            uint64_t v = 0;
            while (n > 0)
            {
                const int step = std::min(n, 16);
                v = (v << step) | bits.read(step);
                n -= step;
            }
            return v;
        };
        uint64_t offset = firstOffset, lastSelf = 0;
        std::vector<uint8_t> raw(size_t(hunks) * 12); // the map as its CRC covers it
        for (uint32_t i = 0; i < hunks; ++i)
        {
            Hunk &h = m_map[i];
            h.offset = offset;
            if (h.type < 4)
            {
                h.length = static_cast<uint32_t>(wide(lengthBits));
                offset += h.length;
                h.crc = static_cast<uint16_t>(bits.read(16));
            }
            else if (h.type == kNone)
            {
                h.length = m_hunkBytes;
                offset += h.length;
                h.crc = static_cast<uint16_t>(bits.read(16));
            }
            else if (h.type == kSelf)
                h.offset = lastSelf = wide(selfBits);
            else if (h.type == kSelf0 || h.type == kSelf1)
            {
                if (h.type == kSelf1)
                    ++lastSelf;
                h.type = kSelf;
                h.offset = lastSelf;
            }
            else
                return fail(); // parent hunks: refused above
            uint8_t *r = raw.data() + size_t(i) * 12;
            r[0] = h.type;
            for (int k = 0; k < 3; ++k)
                r[1 + k] = static_cast<uint8_t>(h.length >> (16 - 8 * k));
            for (int k = 0; k < 6; ++k)
                r[4 + k] = static_cast<uint8_t>(h.offset >> (40 - 8 * k));
            r[10] = static_cast<uint8_t>(h.crc >> 8);
            r[11] = static_cast<uint8_t>(h.crc);
        }
        if (bits.overrun() || crc16(raw.data(), raw.size()) != mapCrc)
            return fail();
        return true;
    }

    bool ChdReader::decodeHunk(uint32_t index, uint8_t *out) const
    {
        // a "self" hunk repeats an earlier one (always earlier: no loops)
        while (m_map[index].type == kSelf)
        {
            const uint64_t other = m_map[index].offset;
            if (other >= index)
                return false;
            index = static_cast<uint32_t>(other);
        }
        const Hunk &h = m_map[index];
        if (!m_codecs[0] && h.offset == 0) // uncompressed CHD: a hunk never written
        {
            std::memset(out, 0, m_hunkBytes);
            return true;
        }
        if (h.offset > m_fileSize || h.length > m_fileSize - h.offset)
            return false;
        const uint8_t *in = m_file + h.offset;
        if (h.type == kNone)
        {
            std::memcpy(out, in, m_hunkBytes);
            return !m_codecs[0] || crc16(out, m_hunkBytes) == h.crc;
        }
        bool ok = false;
        switch (m_codecs[h.type & 3])
        {
        case kZlib: ok = inflateRaw(in, h.length, out, m_hunkBytes); break;
        case kLzma: ok = lzmaDecompress(in, h.length, out, m_hunkBytes); break;
        case kHuff: ok = huffmanDecompress(in, h.length, out, m_hunkBytes); break;
        case kFlac: ok = flacDecompress(in, h.length, out, m_hunkBytes); break;
        default: break;
        }
        return ok && crc16(out, m_hunkBytes) == h.crc;
    }

    const uint8_t *ChdReader::cachedHunk(uint32_t index) const
    {
        const auto it = m_cached.find(index);
        if (it == m_cached.end())
            return nullptr;
        m_cache.splice(m_cache.begin(), m_cache, it->second);
        return it->second->second.data();
    }

    void ChdReader::keepHunk(uint32_t index, const uint8_t *data) const
    {
        if (m_cached.count(index)) // another thread decoded it meanwhile
            return;
        std::vector<uint8_t> bytes;
        if (m_cache.size() >= kCacheHunks)
        {
            bytes = std::move(m_cache.back().second);
            m_cached.erase(m_cache.back().first);
            m_cache.pop_back();
        }
        bytes.assign(data, data + m_hunkBytes);
        m_cache.emplace_front(index, std::move(bytes));
        m_cached[index] = m_cache.begin();
    }

    // The cached part of a read is copied under the lock; the rest is decoded outside it (a small read of another thread,
    // the sound's, does not wait for a large one) and on several threads when there is enough of it: LZMA on one core
    // was about 20 MB/s, which the game's streaming bursts and loading screens waited for.
    bool ChdReader::read(uint64_t offset, size_t byteCount, void *dst) const
    {
        if (offset > m_logical || byteCount > m_logical - offset)
            return false;
        if (!byteCount)
            return true;
        uint8_t *out = static_cast<uint8_t *>(dst);
        const uint64_t end = offset + byteCount;
        // hunk `index`'s part of the request
        auto give = [&](uint32_t index, const uint8_t *hunk) {
            const uint64_t start = static_cast<uint64_t>(index) * m_hunkBytes;
            const uint64_t from = std::max(start, offset), to = std::min<uint64_t>(start + m_hunkBytes, end);
            std::memcpy(out + (from - offset), hunk + (from - start), static_cast<size_t>(to - from));
        };

        std::vector<uint32_t> missing;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const uint32_t last = static_cast<uint32_t>((end - 1) / m_hunkBytes);
            for (uint32_t index = static_cast<uint32_t>(offset / m_hunkBytes); index <= last; ++index)
                if (const uint8_t *hunk = cachedHunk(index))
                    give(index, hunk);
                else
                    missing.push_back(index);
        }
        if (missing.empty())
            return true;

        std::vector<uint8_t> decoded(missing.size() * m_hunkBytes);
        std::atomic<size_t> next{0};
        std::atomic<bool> ok{true};
        auto work = [&] {
            for (size_t i = next++; i < missing.size() && ok; i = next++)
                if (!decodeHunk(missing[i], decoded.data() + i * m_hunkBytes))
                {
                    std::fprintf(stderr, "[chd] hunk %u does not decode: a damaged CHD? (chdman verify)\n", missing[i]);
                    ok = false;
                }
        };
        // one helper per 8 hunks (32 KB), a quarter of the machine at most: the game's own threads keep their cores
        const size_t threads = std::min<size_t>({missing.size() / 8, kDecodeThreads, std::thread::hardware_concurrency() / 4});
        std::vector<std::thread> helpers;
        for (size_t i = 1; i < threads; ++i)
            helpers.emplace_back(work);
        work();
        for (std::thread &t : helpers)
            t.join();
        if (!ok)
            return false;

        std::lock_guard<std::mutex> lock(m_mutex);
        for (size_t i = 0; i < missing.size(); ++i)
        {
            give(missing[i], decoded.data() + i * m_hunkBytes);
            // a read far larger than the cache would only push everything out
            if (missing.size() - i <= kCacheHunks)
                keepHunk(missing[i], decoded.data() + i * m_hunkBytes);
        }
        return true;
    }
}
