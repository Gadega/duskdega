#include "png_write.hpp"

#include <cstdlib>
#include <cstring>

namespace ps3::png {
namespace {

uint32_t crc_table[256];

void make_crc_table() {
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        crc_table[n] = c;
    }
}

uint32_t crc(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    for (size_t i = 0; i < n; ++i) {
        c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    }
    return c;
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v >> 24));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

void chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t size) {
    put32(out, static_cast<uint32_t>(size));
    const size_t at = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + size);
    put32(out, crc(&out[at], size + 4) ^ 0xFFFFFFFFu);
}

// ---- Deflate with the fixed Huffman codes (RFC 1951 3.2.6) and LZ77 matches ----------------------------------------

struct Bits {
    std::vector<uint8_t>& out;
    uint32_t acc = 0;
    int n = 0;

    void put(uint32_t v, int count) { // least significant bit first
        acc |= v << n;
        n += count;
        while (n >= 8) {
            out.push_back(static_cast<uint8_t>(acc));
            acc >>= 8;
            n -= 8;
        }
    }
    void huff(uint32_t code, int len) { // Huffman codes go most significant bit first
        uint32_t r = 0;
        for (int i = 0; i < len; ++i) {
            r |= ((code >> i) & 1) << (len - 1 - i);
        }
        put(r, len);
    }
    void flush() {
        if (n > 0) {
            out.push_back(static_cast<uint8_t>(acc));
        }
        acc = 0;
        n = 0;
    }
};

void literal(Bits& b, int v) {
    if (v < 144) {
        b.huff(0x30 + v, 8);
    } else if (v < 256) {
        b.huff(0x190 + v - 144, 9);
    } else if (v < 280) {
        b.huff(v - 256, 7);
    } else {
        b.huff(0xC0 + v - 280, 8);
    }
}

const uint16_t LenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                              31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t LenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t DistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                               193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t DistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void match(Bits& b, int len, int dist) {
    int i = 28;
    while (LenBase[i] > len) {
        --i;
    }
    literal(b, 257 + i);
    b.put(static_cast<uint32_t>(len - LenBase[i]), LenExtra[i]);
    int d = 29;
    while (DistBase[d] > dist) {
        --d;
    }
    b.huff(static_cast<uint32_t>(d), 5);
    b.put(static_cast<uint32_t>(dist - DistBase[d]), DistExtra[d]);
}

void deflate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    constexpr int Window = 32768, HashSize = 1 << 15, MaxChain = 64, MaxLen = 258;
    std::vector<int32_t> head(HashSize, -1), prev(in.size(), -1);
    const int size = static_cast<int>(in.size());
    auto hash = [&](int i) { return ((in[i] << 10) ^ (in[i + 1] << 5) ^ in[i + 2]) & (HashSize - 1); };
    auto insert = [&](int i) {
        if (i + 2 < size) {
            const int h = hash(i);
            prev[i] = head[h];
            head[h] = i;
        }
    };
    Bits b{out};
    b.put(1, 1); // the last block
    b.put(1, 2); // fixed codes
    int i = 0;
    while (i < size) {
        int bestLen = 0, bestDist = 0;
        if (i + 2 < size) {
            int cand = head[hash(i)], chain = MaxChain;
            const int limit = size - i < MaxLen ? size - i : MaxLen;
            while (cand >= 0 && i - cand <= Window && chain-- > 0) {
                int l = 0;
                while (l < limit && in[cand + l] == in[i + l]) {
                    ++l;
                }
                if (l > bestLen) {
                    bestLen = l;
                    bestDist = i - cand;
                    if (l == limit) {
                        break;
                    }
                }
                cand = prev[cand];
            }
        }
        if (bestLen >= 3) {
            match(b, bestLen, bestDist);
            for (int k = 0; k < bestLen; ++k) {
                insert(i + k);
            }
            i += bestLen;
        } else {
            literal(b, in[i]);
            insert(i);
            ++i;
        }
    }
    literal(b, 256);
    b.flush();
}

int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

} // namespace

std::vector<uint8_t> encode(const uint8_t* rgba, uint32_t width, uint32_t height, const char* comment) {
    if (crc_table[1] == 0) {
        make_crc_table();
    }
    // Each row with the filter that leaves the smallest numbers (PNG's usual choice).
    const size_t stride = static_cast<size_t>(width) * 4;
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(height) * (stride + 1));
    std::vector<uint8_t> zero(stride, 0), row(stride), best(stride);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* cur = rgba + y * stride;
        const uint8_t* up = y > 0 ? cur - stride : zero.data();
        long bestSum = -1;
        int bestType = 0;
        for (int type = 0; type < 5; ++type) {
            long sum = 0;
            for (size_t x = 0; x < stride; ++x) {
                const int a = x >= 4 ? cur[x - 4] : 0, b = up[x], c = x >= 4 ? up[x - 4] : 0;
                const int pred = type == 0 ? 0 : type == 1 ? a : type == 2 ? b : type == 3 ? (a + b) / 2 : paeth(a, b, c);
                row[x] = static_cast<uint8_t>(cur[x] - pred);
                sum += static_cast<int8_t>(row[x]) < 0 ? -static_cast<int8_t>(row[x]) : row[x];
            }
            if (bestSum < 0 || sum < bestSum) {
                bestSum = sum;
                bestType = type;
                best = row;
            }
        }
        raw.push_back(static_cast<uint8_t>(bestType));
        raw.insert(raw.end(), best.begin(), best.end());
    }
    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x9C);
    deflate(raw, z);
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    put32(z, b << 16 | a);

    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> out(sig, sig + 8);
    std::vector<uint8_t> ihdr;
    put32(ihdr, width);
    put32(ihdr, height);
    ihdr.push_back(8); // bit depth
    ihdr.push_back(6); // RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk(out, "IHDR", ihdr.data(), ihdr.size());
    if (comment != nullptr) {
        std::vector<uint8_t> text;
        const char key[] = "Comment";
        text.insert(text.end(), key, key + sizeof(key)); // with its 0
        text.insert(text.end(), comment, comment + std::strlen(comment));
        chunk(out, "tEXt", text.data(), text.size());
    }
    // 8 KB data chunks, as libpng writes them.
    for (size_t at = 0; at < z.size(); at += 8192) {
        chunk(out, "IDAT", &z[at], z.size() - at < 8192 ? z.size() - at : 8192);
    }
    chunk(out, "IEND", nullptr, 0);
    return out;
}

} // namespace ps3::png
