// kraken.h — header-only C++20 port of the Kraken (newLZ) chunk decoder for PFSv3 Kraken blocks.
//
// Faithful port of third_party/Packwright/src/Packwright.Pkg/PFS/Compression/Oodle/KrakenDecoder.cs
// (LibProsperoPkg, GPLv3). The Kraken component is GPL-3.0 — see third_party/Kraken-NOTICE.md.
//
// Supported chunk-decode (DecodeBytes) array types: 0 (raw / memcpy-short) and 2/4 (Huffman, both
// code-length encodings + single/triple stream split). Types 1 (TANS), 3 (RLE) and 5 (recursive /
// multi-array) are reported as UnsupportedEntropy rather than silently failing. Level-7 nwonly blocks
// observed in PS5 packages use only raw + Huffman.
//
// A PFS block (the section-7 payload) is one or two internal newLZ chunks of at most 128 KiB each,
// selected by the on-disk boundary flag byte. Each sub-chunk is INDEPENDENT (newLZ or bare-entropy),
// decoded per DecodeSubChunk below.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace kraken {

enum class Status : int {
    Success = 0,
    Malformed = 1,            // framing / sizes / arrays inconsistent (corrupt or unexpected input)
    UnsupportedEntropy = 2,   // entropy array used a coding not implemented (TANS/RLE/recursive)
    UnsupportedExcessMode = 3,
};

namespace detail {

constexpr size_t ChunkMax = 0x20000; // a single newLZ chunk decodes at most 128 KiB
constexpr size_t SeedSize = 8;

// Boundary flag byte bits (the on-disk id=3 entry's per-chunk markers). The low nibble describes the
// first sub-chunk, the high nibble the second. Sub-chunk 0 always decodes at position 0, so its restart
// bit carries no extra information; the verbatim-copy bits agree with the authoritative size test
// (compressed length == uncompressed length) and are not read.
constexpr int Chunk0SubLitBit = 0x01; // chunk0 literal model: set = sub/delta (mode 0), clear = raw (mode 1)
constexpr int Chunk0NewLzBit  = 0x02; // chunk0 is newLZ; clear = bare-entropy array
constexpr int Chunk1SubLitBit = 0x10; // chunk1 literal model (same encoding as chunk0)
constexpr int Chunk1NewLzBit  = 0x20; // chunk1 is newLZ; clear = bare-entropy array
constexpr int Chunk1RestartBit = 0x40; // chunk1 decodes at output position 0 instead of ChunkMax

// ---- bit / byte helpers -----------------------------------------------------------------------
inline int Bsr(uint32_t x) { return x == 0 ? 0 : 31 - __builtin_clz(x); }
inline int Bsf(uint32_t x) { return x == 0 ? 0 : __builtin_ctz(x); }
inline int Clz(uint32_t x) { return x == 0 ? 31 : __builtin_clz(x); }

// NOTE: named kyl_rotl32, not RotateLeft32 — MinGW's windows.h pulls in x86intrin.h, whose
// __rold macro collides with a RotateLeft* identifier and breaks parsing.
inline uint32_t kyl_rotl32(uint32_t val, int n) {
    n &= 31;
    return n == 0 ? val : (val << n) | (val >> (32 - n));
}

inline uint8_t At(const uint8_t* b, size_t n, size_t i) {
    return i < n ? b[i] : (uint8_t)0;
}

inline uint32_t ReadLE32(const uint8_t* b, size_t n, size_t off) {
    uint32_t r = 0;
    for (int i = 0; i < 4; i++)
        if (off + (size_t)i < n) r |= (uint32_t)b[off + (size_t)i] << (8 * i);
    return r;
}

inline uint64_t ReadLE64(const uint8_t* b, size_t n, size_t off) {
    uint64_t r = 0;
    for (int i = 0; i < 8; i++)
        if (off + (size_t)i < n) r |= (uint64_t)b[off + (size_t)i] << (8 * i);
    return r;
}

inline void WriteLE32(uint8_t* b, size_t n, size_t off, uint32_t v) {
    for (int i = 0; i < 4; i++)
        if (off + (size_t)i < n) b[off + (size_t)i] = (uint8_t)(v >> (8 * i));
}

inline void WriteLE64(uint8_t* b, size_t n, size_t off, uint64_t v) {
    for (int i = 0; i < 8; i++)
        if (off + (size_t)i < n) b[off + (size_t)i] = (uint8_t)(v >> (8 * i));
}

inline uint32_t BSwap32(uint32_t v) {
    return __builtin_bswap32(v);
}
inline uint64_t BSwap64(uint64_t v) {
    return __builtin_bswap64(v);
}

// ---- Golomb-Rice decode tables (BuildRiceVal / BuildRiceLen) ----------------------------------
inline const uint32_t* RiceVal() {
    static const uint32_t t[256] = {
        0x80000000, 0x00000007, 0x10000006, 0x00000006, 0x20000005, 0x00000105, 0x10000005, 0x00000005,
        0x30000004, 0x00000204, 0x10000104, 0x00000104, 0x20000004, 0x00010004, 0x10000004, 0x00000004,
        0x40000003, 0x00000303, 0x10000203, 0x00000203, 0x20000103, 0x00010103, 0x10000103, 0x00000103,
        0x30000003, 0x00020003, 0x10010003, 0x00010003, 0x20000003, 0x01000003, 0x10000003, 0x00000003,
        0x50000002, 0x00000402, 0x10000302, 0x00000302, 0x20000202, 0x00010202, 0x10000202, 0x00000202,
        0x30000102, 0x00020102, 0x10010102, 0x00010102, 0x20000102, 0x01000102, 0x10000102, 0x00000102,
        0x40000002, 0x00030002, 0x10020002, 0x00020002, 0x20010002, 0x01010002, 0x10010002, 0x00010002,
        0x30000002, 0x02000002, 0x11000002, 0x01000002, 0x20000002, 0x00000012, 0x10000002, 0x00000002,
        0x60000001, 0x00000501, 0x10000401, 0x00000401, 0x20000301, 0x00010301, 0x10000301, 0x00000301,
        0x30000201, 0x00020201, 0x10010201, 0x00010201, 0x20000201, 0x01000201, 0x10000201, 0x00000201,
        0x40000101, 0x00030101, 0x10020101, 0x00020101, 0x20010101, 0x01010101, 0x10010101, 0x00010101,
        0x30000101, 0x02000101, 0x11000101, 0x01000101, 0x20000101, 0x00000111, 0x10000101, 0x00000101,
        0x50000001, 0x00040001, 0x10030001, 0x00030001, 0x20020001, 0x01020001, 0x10020001, 0x00020001,
        0x30010001, 0x02010001, 0x11010001, 0x01010001, 0x20010001, 0x00010011, 0x10010001, 0x00010001,
        0x40000001, 0x03000001, 0x12000001, 0x02000001, 0x21000001, 0x01000011, 0x11000001, 0x01000001,
        0x30000001, 0x00000021, 0x10000011, 0x00000011, 0x20000001, 0x00001001, 0x10000001, 0x00000001,
        0x70000000, 0x00000600, 0x10000500, 0x00000500, 0x20000400, 0x00010400, 0x10000400, 0x00000400,
        0x30000300, 0x00020300, 0x10010300, 0x00010300, 0x20000300, 0x01000300, 0x10000300, 0x00000300,
        0x40000200, 0x00030200, 0x10020200, 0x00020200, 0x20010200, 0x01010200, 0x10010200, 0x00010200,
        0x30000200, 0x02000200, 0x11000200, 0x01000200, 0x20000200, 0x00000210, 0x10000200, 0x00000200,
        0x50000100, 0x00040100, 0x10030100, 0x00030100, 0x20020100, 0x01020100, 0x10020100, 0x00020100,
        0x30010100, 0x02010100, 0x11010100, 0x01010100, 0x20010100, 0x00010110, 0x10010100, 0x00010100,
        0x40000100, 0x03000100, 0x12000100, 0x02000100, 0x21000100, 0x01000110, 0x11000100, 0x01000100,
        0x30000100, 0x00000120, 0x10000110, 0x00000110, 0x20000100, 0x00001100, 0x10000100, 0x00000100,
        0x60000000, 0x00050000, 0x10040000, 0x00040000, 0x20030000, 0x01030000, 0x10030000, 0x00030000,
        0x30020000, 0x02020000, 0x11020000, 0x01020000, 0x20020000, 0x00020010, 0x10020000, 0x00020000,
        0x40010000, 0x03010000, 0x12010000, 0x02010000, 0x21010000, 0x01010010, 0x11010000, 0x01010000,
        0x30010000, 0x00010020, 0x10010010, 0x00010010, 0x20010000, 0x00011000, 0x10010000, 0x00010000,
        0x50000000, 0x04000000, 0x13000000, 0x03000000, 0x22000000, 0x02000010, 0x12000000, 0x02000000,
        0x31000000, 0x01000020, 0x11000010, 0x01000010, 0x21000000, 0x01001000, 0x11000000, 0x01000000,
        0x40000000, 0x00000030, 0x10000020, 0x00000020, 0x20000010, 0x00001010, 0x10000010, 0x00000010,
        0x30000000, 0x00002000, 0x10001000, 0x00001000, 0x20000000, 0x00100000, 0x10000000, 0x00000000,
    };
    return &t[0];
}

inline const uint8_t* RiceLen() {
    static const uint8_t t[256] = {
        0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4, 1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
        1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
        1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
        2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
        1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
        2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
        2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
        3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7, 4, 5, 5, 6, 5, 6, 6, 7, 5, 6, 6, 7, 6, 7, 7, 8,
    };
    return &t[0];
}

// ---- RefBitReader2 (Golomb-Rice bit positioner) -----------------------------------------------
struct RefBitReader2 {
    const uint8_t* B = nullptr;
    size_t N = 0;
    size_t P = 0;
    size_t PEnd = 0;
    int BitPos = 0;
};

// ---- RefBitReader — MSB-first bit reader (24-bit refill window), forward & backward ------------
struct RefBitReader {
    const uint8_t* B = nullptr;
    size_t N = 0;
    size_t P = 0;      // current byte index
    size_t Bound = 0;  // forward: high bound (exclusive); backward: low bound (inclusive)
    uint32_t Bits = 0;
    int BitPos = 24;
    bool bwd = false;

    static RefBitReader Forward(const uint8_t* b, size_t n, size_t start, size_t end) {
        RefBitReader r;
        r.B = b; r.N = n; r.P = start; r.Bound = end; r.Bits = 0; r.BitPos = 24; r.bwd = false;
        r.RefillF();
        return r;
    }

    static RefBitReader Backward(const uint8_t* b, size_t n, size_t low, size_t high) {
        RefBitReader r;
        r.B = b; r.N = n; r.P = high; r.Bound = low; r.Bits = 0; r.BitPos = 24; r.bwd = true;
        r.RefillB();
        return r;
    }

    void Refill() { if (bwd) RefillB(); else RefillF(); }

    void RefillF() {
        while (BitPos > 0) {
            Bits |= (uint32_t)(P < Bound ? B[P] : 0) << BitPos;
            BitPos -= 8;
            P++;
        }
    }

    void RefillB() {
        while (BitPos > 0) {
            P--;
            Bits |= (uint32_t)(P >= Bound ? B[P] : 0) << BitPos;
            BitPos -= 8;
        }
    }

    int ReadBit() {
        Refill();
        int r = (int)(Bits >> 31);
        Bits <<= 1; BitPos += 1;
        return r;
    }

    int ReadBitNoRefill() {
        int r = (int)(Bits >> 31);
        Bits <<= 1; BitPos += 1;
        return r;
    }

    uint32_t ReadBitsNoRefill(int n) {
        uint32_t r = Bits >> (32 - n);
        Bits <<= n; BitPos += n;
        return r;
    }

    uint32_t ReadBitsNoRefillZero(int n) {
        uint32_t r = Bits >> 1 >> (31 - n);
        Bits <<= n; BitPos += n;
        return r;
    }

    int ReadFluff(int numSymbols) {
        if (numSymbols == 256) return 0;
        int x = 257 - numSymbols;
        if (x > numSymbols) x = numSymbols;
        x *= 2;
        int y = Bsr((uint32_t)(x - 1)) + 1;
        uint32_t v = Bits >> (32 - y);
        uint32_t z = (uint32_t)((1 << y) - x);
        if ((v >> 1) >= z) {
            Bits <<= y; BitPos += y;
            return (int)(v - z);
        } else {
            Bits <<= (y - 1); BitPos += (y - 1);
            return (int)(v >> 1);
        }
    }

    uint32_t ReadMoreThan24Bits(int n) {
        uint32_t rv;
        if (n <= 24) rv = ReadBitsNoRefillZero(n);
        else { rv = ReadBitsNoRefill(24) << (n - 24); RefillF(); rv += ReadBitsNoRefill(n - 24); }
        RefillF();
        return rv;
    }

    uint32_t ReadMoreThan24BitsB(int n) {
        uint32_t rv;
        if (n <= 24) rv = ReadBitsNoRefillZero(n);
        else { rv = ReadBitsNoRefill(24) << (n - 24); RefillB(); rv += ReadBitsNoRefill(n - 24); }
        RefillB();
        return rv;
    }

    uint32_t ReadDistance(uint32_t v) {
        uint32_t w, m, rv; int n;
        if (v < 0xF0) {
            n = (int)(v >> 4) + 4;
            w = kyl_rotl32(Bits | 1, n);
            BitPos += n;
            m = (2u << n) - 1;
            Bits = w & ~m;
            rv = ((w & m) << 4) + (v & 0xF) - 248;
        } else {
            n = (int)(v - 0xF0) + 4;
            w = kyl_rotl32(Bits | 1, n);
            BitPos += n;
            m = (2u << n) - 1;
            Bits = w & ~m;
            rv = 8322816 + ((w & m) << 12);
            RefillF();
            rv += Bits >> 20;
            BitPos += 12;
            Bits <<= 12;
        }
        RefillF();
        return rv;
    }

    uint32_t ReadDistanceB(uint32_t v) {
        uint32_t w, m, rv; int n;
        if (v < 0xF0) {
            n = (int)(v >> 4) + 4;
            w = kyl_rotl32(Bits | 1, n);
            BitPos += n;
            m = (2u << n) - 1;
            Bits = w & ~m;
            rv = ((w & m) << 4) + (v & 0xF) - 248;
        } else {
            n = (int)(v - 0xF0) + 4;
            w = kyl_rotl32(Bits | 1, n);
            BitPos += n;
            m = (2u << n) - 1;
            Bits = w & ~m;
            rv = 8322816 + ((w & m) << 12);
            RefillB();
            rv += Bits >> 20;
            BitPos += 12;
            Bits <<= 12;
        }
        RefillB();
        return rv;
    }

    bool ReadLength(uint32_t* v) {
        *v = 0;
        int n = 31 - Bsr(Bits);
        if (n > 12) return false;
        BitPos += n; Bits <<= n; RefillF();
        n += 7;
        BitPos += n;
        *v = (Bits >> (32 - n)) - 64;
        Bits <<= n; RefillF();
        return true;
    }

    bool ReadLengthB(uint32_t* v) {
        *v = 0;
        int n = 31 - Bsr(Bits);
        if (n > 12) return false;
        BitPos += n; Bits <<= n; RefillB();
        n += 7;
        BitPos += n;
        *v = (Bits >> (32 - n)) - 64;
        Bits <<= n; RefillB();
        return true;
    }
};

// ---- LzTable — the four decoded streams for one newLZ chunk ------------------------------------
struct LzTable {
    std::vector<uint8_t> LitStream;
    size_t LitStreamSize = 0;
    std::vector<uint8_t> CmdStream;
    size_t CmdStreamSize = 0;
    std::vector<int32_t> OffsStream;
    size_t OffsStreamSize = 0;
    std::vector<int32_t> LenStream;
    size_t LenStreamSize = 0;
};

// ---- forward declarations ----------------------------------------------------------------------
int DecodeBytes(const uint8_t* src, size_t srcLen, size_t sp, size_t srcEnd, size_t outputCap,
                std::vector<uint8_t>& output, size_t& decodedSize);

Status DecodeSubChunk(const uint8_t* src, size_t srcTotalLen, size_t srcLen, size_t srcStart,
                      uint8_t* outBuf, size_t outBufLen, size_t dstStart, size_t dstLen,
                      bool lzEnable, bool restart, int literalMode);

// ===============================================================================================
//  Kraken_ProcessLzRuns  (Type1 = raw literals, Type0 = sub/delta literals)
// ===============================================================================================
inline bool ProcessLzRunsType1(const LzTable& lzt, uint8_t* dst, size_t dstPos, size_t dstEnd, size_t dstStart) {
    const uint8_t* cmd = lzt.CmdStream.data(); int cmdPos = 0; size_t cmdEnd = lzt.CmdStreamSize;
    const int32_t* len = lzt.LenStream.data(); size_t lenPos = 0, lenEnd = lzt.LenStreamSize;
    const uint8_t* lit = lzt.LitStream.data(); size_t litPos = 0, litEnd = lzt.LitStreamSize;
    const int32_t* offs = lzt.OffsStream.data(); size_t offsPos = 0, offsEnd = lzt.OffsStreamSize;

    int recent[7];
    recent[3] = -8; recent[4] = -8; recent[5] = -8;

    while ((size_t)cmdPos < cmdEnd) {
        uint32_t f = cmd[cmdPos++];
        uint32_t litlen = f & 3;
        int offsIndex = (int)(f >> 6);
        uint32_t matchlen = (f >> 2) & 0xF;

        if (litlen == 3) {
            if (lenPos >= lenEnd) return false;
            litlen = (uint32_t)len[lenPos++];
        }
        recent[6] = offsPos < offsEnd ? offs[offsPos] : 0;

        if (litlen != 0) {
            if (litPos + litlen > litEnd || dstPos + litlen > dstEnd) return false;
            for (uint32_t c = 0; c < litlen; c++) dst[dstPos + c] = lit[litPos + c];
            dstPos += litlen; litPos += litlen;
        }

        int offset = recent[offsIndex + 3];
        recent[offsIndex + 3] = recent[offsIndex + 2];
        recent[offsIndex + 2] = recent[offsIndex + 1];
        recent[offsIndex + 1] = recent[offsIndex + 0];
        recent[3] = offset;

        offsPos += ((offsIndex + 1) & 4) >> 2;

        if ((long long)dstPos + offset < (long long)dstStart) return false;
        size_t copyFrom = dstPos + offset;

        uint32_t actual;
        if (matchlen != 15) {
            actual = matchlen + 2;
        } else {
            if (lenPos >= lenEnd) return false;
            actual = 14 + (uint32_t)len[lenPos++];
        }
        if (dstPos + actual > dstEnd) return false;
        for (uint32_t c = 0; c < actual; c++) dst[dstPos + c] = dst[copyFrom + c];
        dstPos += actual;
    }

    if (offsPos != offsEnd || lenPos != lenEnd) return false;
    size_t finalLen = dstEnd - dstPos;
    if (finalLen != litEnd - litPos) return false;
    for (size_t c = 0; c < finalLen; c++) dst[dstPos + c] = lit[litPos + c];
    return true;
}

inline bool ProcessLzRunsType0(const LzTable& lzt, uint8_t* dst, size_t dstPos, size_t dstEnd, size_t dstStart) {
    const uint8_t* cmd = lzt.CmdStream.data(); int cmdPos = 0; size_t cmdEnd = lzt.CmdStreamSize;
    const int32_t* len = lzt.LenStream.data(); size_t lenPos = 0, lenEnd = lzt.LenStreamSize;
    const uint8_t* lit = lzt.LitStream.data(); size_t litPos = 0, litEnd = lzt.LitStreamSize;
    const int32_t* offs = lzt.OffsStream.data(); size_t offsPos = 0, offsEnd = lzt.OffsStreamSize;

    int recent[7];
    recent[3] = -8; recent[4] = -8; recent[5] = -8;
    int lastOffset = -8;

    while ((size_t)cmdPos < cmdEnd) {
        uint32_t f = cmd[cmdPos++];
        uint32_t litlen = f & 3;
        int offsIndex = (int)(f >> 6);
        uint32_t matchlen = (f >> 2) & 0xF;

        if (litlen == 3) {
            if (lenPos >= lenEnd) return false;
            litlen = (uint32_t)len[lenPos++];
        }
        recent[6] = offsPos < offsEnd ? offs[offsPos] : 0;

        if (litlen != 0) {
            if (litPos + litlen > litEnd || dstPos + litlen > dstEnd) return false;
            for (uint32_t c = 0; c < litlen; c++)
                dst[dstPos + c] = (uint8_t)(lit[litPos + c] + dst[dstPos + (size_t)c + lastOffset]);
            dstPos += litlen; litPos += litlen;
        }

        int offset = recent[offsIndex + 3];
        recent[offsIndex + 3] = recent[offsIndex + 2];
        recent[offsIndex + 2] = recent[offsIndex + 1];
        recent[offsIndex + 1] = recent[offsIndex + 0];
        recent[3] = offset;
        lastOffset = offset;

        offsPos += ((offsIndex + 1) & 4) >> 2;

        if ((long long)dstPos + offset < (long long)dstStart) return false;
        size_t copyFrom = dstPos + offset;

        uint32_t actual;
        if (matchlen != 15) {
            actual = matchlen + 2;
        } else {
            if (lenPos >= lenEnd) return false;
            actual = 14 + (uint32_t)len[lenPos++];
        }
        if (dstPos + actual > dstEnd) return false;
        for (uint32_t c = 0; c < actual; c++) dst[dstPos + c] = dst[copyFrom + c];
        dstPos += actual;
    }

    if (offsPos != offsEnd || lenPos != lenEnd) return false;
    size_t finalLen = dstEnd - dstPos;
    if (finalLen != litEnd - litPos) return false;
    for (size_t c = 0; c < finalLen; c++)
        dst[dstPos + c] = (uint8_t)(lit[litPos + c] + dst[dstPos + c + lastOffset]);
    return true;
}

inline bool ProcessLzRuns(int mode, uint8_t* dst, size_t dstStart, size_t dstSize, size_t offset, const LzTable& lzt) {
    size_t dstEnd = dstStart + dstSize;
    size_t start = dstStart + (offset == 0 ? SeedSize : 0);
    size_t dstBaseStart = dstStart - offset; // dst_start = dst - offset
    if (mode == 1)
        return ProcessLzRunsType1(lzt, dst, start, dstEnd, dstBaseStart);
    if (mode == 0)
        return ProcessLzRunsType0(lzt, dst, start, dstEnd, dstBaseStart);
    return false;
}

// ===============================================================================================
//  Huffman: code-length readers, LUT, and the 3-stream scalar core
// ===============================================================================================
inline const uint32_t* CodePrefixOrg() {
    static const uint32_t t[12] = { 0x0, 0x0, 0x2, 0x6, 0xE, 0x1E, 0x3E, 0x7E, 0xFE, 0x1FE, 0x2FE, 0x3FE };
    return &t[0];
}

inline void FillByte(uint8_t* dst, size_t off, uint8_t v, int n) {
    for (int i = 0; i < n; i++) dst[off + i] = v;
}

struct NewHuffLut {
    uint8_t Bits2Len[2048 + 16];
    uint8_t Bits2Sym[2048 + 16];
};

inline int Reverse11(int v) {
    int r = 0;
    for (int k = 0; k < 11; k++) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}

inline void ReverseBitsArray2048(const uint8_t* input, uint8_t* output) {
    for (int i = 0; i < 2048; i++) {
        int j = Reverse11(i);
        output[i] = input[j];
    }
}

inline bool HuffMakeLut(const uint32_t* prefixOrg, uint32_t* prefixCur, NewHuffLut& lut, const uint8_t* syms) {
    uint32_t currslot = 0;
    for (uint32_t i = 1; i < 11; i++) {
        uint32_t start = prefixOrg[i];
        uint32_t count = prefixCur[i] - start;
        if (count != 0) {
            uint32_t stepsize = 1u << (int)(11 - i);
            uint32_t numToSet = count << (int)(11 - i);
            if (currslot + numToSet > 2048) return false;
            FillByte(lut.Bits2Len, (int)currslot, (uint8_t)i, (int)numToSet);
            int p = (int)currslot;
            for (uint32_t j = 0; j != count; j++, p += (int)stepsize)
                FillByte(lut.Bits2Sym, p, syms[start + j], (int)stepsize);
            currslot += numToSet;
        }
    }
    if (prefixCur[11] - prefixOrg[11] != 0) {
        uint32_t numToSet = prefixCur[11] - prefixOrg[11];
        if (currslot + numToSet > 2048) return false;
        FillByte(lut.Bits2Len, (int)currslot, 11, (int)numToSet);
        memcpy(lut.Bits2Sym + currslot, syms + prefixOrg[11], numToSet);
        currslot += numToSet;
    }
    return currslot == 2048;
}

inline int HuffReadCodeLengthsOld(RefBitReader& bits, uint8_t* syms, uint32_t* codePrefix) {
    if (bits.ReadBitNoRefill() != 0) {
        int sym = 0, codelen, numSymbols = 0;
        int avgBitsX4 = 32;
        int forcedBits = (int)bits.ReadBitsNoRefill(2);
        uint32_t thres = 1u << (31 - (int)(20u >> forcedBits));
        int n;
        bool skip = bits.ReadBit() != 0;

        while (true) {
            if (!skip) {
                if ((bits.Bits & 0xFF000000) == 0) return -1;
                sym += (int)bits.ReadBitsNoRefill(2 * (Clz(bits.Bits) + 1)) - 2 + 1;
                if (sym >= 256) break;
            }
            skip = false;

            bits.Refill();
            if ((bits.Bits & 0xFF000000) == 0) return -1;
            n = (int)bits.ReadBitsNoRefill(2 * (Clz(bits.Bits) + 1)) - 2 + 1;
            if (sym + n > 256) return -1;
            bits.Refill();
            numSymbols += n;
            do {
                if (bits.Bits < thres) return -1;
                int lz = Clz(bits.Bits);
                int v = (int)bits.ReadBitsNoRefill(lz + forcedBits + 1) + ((lz - 1) << forcedBits);
                codelen = (-(v & 1) ^ (v >> 1)) + ((avgBitsX4 + 2) >> 2);
                if (codelen < 1 || codelen > 11) return -1;
                avgBitsX4 = codelen + ((3 * avgBitsX4 + 2) >> 2);
                bits.Refill();
                syms[codePrefix[codelen]++] = (uint8_t)sym++;
            } while (--n != 0);

            if (sym == 256) break;
        }
        return (sym == 256 && numSymbols >= 2) ? numSymbols : -1;
    } else {
        int numSymbols = (int)bits.ReadBitsNoRefill(8);
        if (numSymbols == 0) return -1;
        if (numSymbols == 1) {
            syms[0] = (uint8_t)bits.ReadBitsNoRefill(8);
        } else {
            int codelenBits = (int)bits.ReadBitsNoRefill(3);
            if (codelenBits > 4) return -1;
            for (int i = 0; i < numSymbols; i++) {
                bits.Refill();
                int sym = (int)bits.ReadBitsNoRefill(8);
                int codelen = (int)bits.ReadBitsNoRefillZero(codelenBits) + 1;
                if (codelen > 11) return -1;
                syms[codePrefix[codelen]++] = (uint8_t)sym;
            }
        }
        return numSymbols;
    }
}

struct HuffRange { int Symbol; int Num; };

inline bool DecodeGolombRiceLengths(uint8_t* dst, size_t n, int size, RefBitReader2& br) {
    size_t p = br.P, pEnd = br.PEnd;
    size_t dstPos = 0, dstEnd = size;
    if (p >= pEnd) return false;

    int count = -br.BitPos;
    uint32_t v = At(br.B, br.N, p++) & (255u >> br.BitPos);
    for (;;) {
        if (v == 0) {
            count += 8;
        } else {
            uint32_t x = RiceVal()[v];
            uint32_t lo = (uint32_t)count + (x & 0x0F0F0F0F);
            WriteLE32(dst, n, dstPos, lo);
            WriteLE32(dst, n, dstPos + 4, (x >> 4) & 0x0F0F0F0F);
            dstPos += RiceLen()[v];
            if (dstPos >= dstEnd) break;
            count = (int)(x >> 28);
        }
        if (p >= pEnd) return false;
        v = At(br.B, br.N, p++);
    }
    if (dstPos > dstEnd) {
        int nn = (int)dstPos - (int)dstEnd;
        do { v &= v - 1; } while (--nn != 0);
    }
    int bitpos = 0;
    if ((v & 1) == 0) {
        p--;
        int q = Bsf(v);
        bitpos = 8 - q;
    }
    br.P = p;
    br.BitPos = bitpos;
    return true;
}

inline bool DecodeGolombRiceBits(uint8_t* dst, size_t n, int size, int bitcount, RefBitReader2& br) {
    if (bitcount == 0) return true;
    size_t dstPos = 0, dstEnd = size;
    size_t p = br.P;
    int bitpos = br.BitPos;

    int bitsRequired = bitpos + bitcount * size;
    int bytesRequired = (bitsRequired + 7) >> 3;
    if (bytesRequired > (int)(br.PEnd - p)) return false;

    br.P = p + (bitsRequired >> 3);
    br.BitPos = bitsRequired & 7;

    uint64_t bak = ReadLE64(dst, n, dstEnd);

    if (bitcount == 1) {
        do {
            uint64_t bits = (uint8_t)(BSwap32(ReadLE32(br.B, br.N, p)) >> (24 - bitpos));
            p += 1;
            bits = (bits | (bits << 28)) & 0xF0000000Full;
            bits = (bits | (bits << 14)) & 0x3000300030003ull;
            bits = (bits | (bits << 7)) & 0x0101010101010101ull;
            uint64_t cur = ReadLE64(dst, n, dstPos);
            WriteLE64(dst, n, dstPos, cur * 2 + BSwap64(bits));
            dstPos += 8;
        } while (dstPos < dstEnd);
    } else if (bitcount == 2) {
        do {
            uint64_t bits = (uint16_t)(BSwap32(ReadLE32(br.B, br.N, p)) >> (16 - bitpos));
            p += 2;
            bits = (bits | (bits << 24)) & 0xFF000000FFull;
            bits = (bits | (bits << 12)) & 0xF000F000F000Full;
            bits = (bits | (bits << 6)) & 0x0303030303030303ull;
            uint64_t cur = ReadLE64(dst, n, dstPos);
            WriteLE64(dst, n, dstPos, cur * 4 + BSwap64(bits));
            dstPos += 8;
        } while (dstPos < dstEnd);
    } else { // bitcount == 3
        do {
            uint64_t bits = (uint64_t)((BSwap32(ReadLE32(br.B, br.N, p)) >> (8 - bitpos)) & 0xFFFFFF);
            p += 3;
            bits = (bits | (bits << 20)) & 0xFFF00000FFFull;
            bits = (bits | (bits << 10)) & 0x3F003F003F003Full;
            bits = (bits | (bits << 5)) & 0x0707070707070707ull;
            uint64_t cur = ReadLE64(dst, n, dstPos);
            WriteLE64(dst, n, dstPos, cur * 8 + BSwap64(bits));
            dstPos += 8;
        } while (dstPos < dstEnd);
    }
    WriteLE64(dst, n, dstEnd, bak);
    return true;
}

inline int HuffReadCodeLengthsNew(RefBitReader& bits, uint8_t* syms, uint32_t* codePrefix) {
    int forcedBits = (int)bits.ReadBitsNoRefill(2);
    int numSymbols = (int)bits.ReadBitsNoRefill(8) + 1;
    int fluff = bits.ReadFluff(numSymbols);

    std::vector<uint8_t> codeLen(512 + 16, 0);
    RefBitReader2 br2;
    br2.B = bits.B;
    br2.N = bits.N;
    br2.BitPos = (bits.BitPos - 24) & 7;
    br2.PEnd = bits.Bound;
    br2.P = bits.P - ((24 - bits.BitPos + 7) >> 3);

    if (!DecodeGolombRiceLengths(codeLen.data(), codeLen.size(), numSymbols + fluff, br2)) return -1;
    for (int z = 0; z < 16; z++) codeLen[numSymbols + fluff + z] = 0;
    if (!DecodeGolombRiceBits(codeLen.data(), codeLen.size(), numSymbols, forcedBits, br2)) return -1;

    // Reset the bit decoder onto br2's position.
    bits.BitPos = 24;
    bits.P = br2.P;
    bits.Bits = 0;
    bits.Refill();
    bits.Bits <<= br2.BitPos;
    bits.BitPos += br2.BitPos;

    uint32_t runningSum = 0x1e;
    for (int i = 0; i < numSymbols; i++) {
        int v = codeLen[i];
        v = -(v & 1) ^ (v >> 1);
        int cl = v + (int)(runningSum >> 2) + 1;
        if (cl < 1 || cl > 11) return -1;
        codeLen[i] = (uint8_t)cl;
        runningSum = (uint32_t)((int)runningSum + v);
    }

    HuffRange range[128];
    int ranges = 0;
    {
        // HuffConvertToRanges(range, numSymbols, fluff, codeLen, numSymbols, ref bits) inlined.
        int numRanges = fluff >> 1, v, symIdx = 0;
        int symlenOff = numSymbols; // base offset into codeLen; advances by 2 per range
        int numSymbolsBefore = numSymbols;
        int symsUsed = 0;
        bool ok = true;

        if ((fluff & 1) != 0) {
            bits.Refill();
            v = codeLen[symlenOff++]; // consume the first length entry
            if (v >= 8) ok = false;
            else
                symIdx = (int)bits.ReadBitsNoRefill(v + 1) + (1 << (v + 1)) - 1;
        }

        if (ok) {
            for (int i = 0; i < numRanges; i++) {
                bits.Refill();
                v = codeLen[symlenOff];
                if (v >= 9) { ok = false; break; }
                int num = (int)bits.ReadBitsNoRefillZero(v) + (1 << v);
                v = codeLen[symlenOff + 1];
                if (v >= 8) { ok = false; break; }
                int space = (int)bits.ReadBitsNoRefill(v + 1) + (1 << (v + 1)) - 1;
                range[i].Symbol = symIdx;
                range[i].Num = num;
                symsUsed += num;
                symIdx += num + space;
                symlenOff += 2;
            }
        }

        if (ok && (symIdx >= 256 || symsUsed >= numSymbolsBefore ||
                   symIdx + numSymbolsBefore - symsUsed > 256))
            ok = false;

        if (ok) {
            range[numRanges].Symbol = symIdx;
            range[numRanges].Num = numSymbolsBefore - symsUsed;
            ranges = numRanges + 1;
        }
    }
    if (ranges <= 0) return -1;

    int cp = 0;
    for (int i = 0; i < ranges; i++) {
        int sym = range[i].Symbol;
        int nn = range[i].Num;
        do {
            syms[codePrefix[codeLen[cp++]]++] = (uint8_t)sym++;
        } while (--nn != 0);
    }
    return numSymbols;
}

// 3-stream scalar Huffman core (scalar tail only — no SIMD fast path).
struct HuffReader {
    const uint8_t* B = nullptr;
    size_t N = 0;
    uint8_t* Out = nullptr;
    size_t Src = 0, SrcEnd = 0, SrcMid = 0, SrcMidOrg = 0;
    uint32_t SrcBits = 0, SrcMidBits = 0, SrcEndBits = 0;
    int SrcBitpos = 0, SrcMidBitpos = 0, SrcEndBitpos = 0;
    size_t OutOff = 0, OutEnd = 0;
};

inline bool DecodeBytesCore(HuffReader& hr, const NewHuffLut& lut) {
    const uint8_t* B = hr.B;
    uint8_t* outp = hr.Out;
    const uint8_t* b2len = lut.Bits2Len;
    const uint8_t* b2sym = lut.Bits2Sym;

    size_t src = hr.Src;
    uint32_t srcBits = hr.SrcBits;
    int srcBitpos = hr.SrcBitpos;
    size_t srcMid = hr.SrcMid;
    uint32_t srcMidBits = hr.SrcMidBits;
    int srcMidBitpos = hr.SrcMidBitpos;
    size_t srcEnd = hr.SrcEnd;
    uint32_t srcEndBits = hr.SrcEndBits;
    int srcEndBitpos = hr.SrcEndBitpos;

    size_t dst = hr.OutOff;
    size_t dstEnd = hr.OutEnd;

    if (src > srcMid)
        return false;

    int k, n;
    for (;;) {
        if (dst >= dstEnd) break;

        if (srcMid - src <= 1) {
            if (srcMid - src == 1) srcBits |= (uint32_t)B[src] << srcBitpos;
        } else {
            srcBits |= (uint32_t)(B[src] | (B[src + 1] << 8)) << srcBitpos;
        }
        k = (int)(srcBits & 0x7FF);
        n = b2len[k];
        srcBitpos -= n;
        srcBits >>= n;
        outp[dst++] = b2sym[k];
        src += (7 - srcBitpos) >> 3;
        srcBitpos &= 7;

        if (dst < dstEnd) {
            if (srcEnd - srcMid <= 1) {
                if (srcEnd - srcMid == 1) {
                    srcEndBits |= (uint32_t)B[srcMid] << srcEndBitpos;
                    srcMidBits |= (uint32_t)B[srcMid] << srcMidBitpos;
                }
            } else {
                uint32_t vv = (uint32_t)(B[srcEnd - 2] | (B[srcEnd - 1] << 8));
                srcEndBits |= (((vv >> 8) | (vv << 8)) & 0xFFFF) << srcEndBitpos;
                srcMidBits |= (uint32_t)(B[srcMid] | (B[srcMid + 1] << 8)) << srcMidBitpos;
            }
            k = (int)(srcEndBits & 0x7FF);
            n = b2len[k];
            outp[dst++] = b2sym[k];
            srcEndBitpos -= n;
            srcEndBits >>= n;
            srcEnd -= (7 - srcEndBitpos) >> 3;
            srcEndBitpos &= 7;
            if (dst < dstEnd) {
                k = (int)(srcMidBits & 0x7FF);
                n = b2len[k];
                outp[dst++] = b2sym[k];
                srcMidBitpos -= n;
                srcMidBits >>= n;
                srcMid += (7 - srcMidBitpos) >> 3;
                srcMidBitpos &= 7;
            }
        }
        if (src > srcMid || srcMid > srcEnd)
            return false;
    }
    if (src != hr.SrcMidOrg || srcEnd != srcMid)
        return false;
    return true;
}

inline int DecodeBytesType12(const uint8_t* src, size_t srcLen, size_t srcStart, size_t srcSize,
                             uint8_t* output, size_t outputSize, int type) {
    size_t srcEnd = srcStart + srcSize;
    RefBitReader bits = RefBitReader::Forward(src, srcLen, srcStart, srcEnd);

    uint32_t codePrefix[12];
    memcpy(codePrefix, CodePrefixOrg(), sizeof(codePrefix));
    uint8_t syms[1280];

    int numSyms;
    if (bits.ReadBitNoRefill() == 0)
        numSyms = HuffReadCodeLengthsOld(bits, syms, codePrefix);
    else if (bits.ReadBitNoRefill() == 0)
        numSyms = HuffReadCodeLengthsNew(bits, syms, codePrefix);
    else
        return -1;

    if (numSyms < 1)
        return -1;

    size_t sp = bits.P - ((24 - bits.BitPos) / 8);

    if (numSyms == 1) {
        // A single-symbol array carries no payload streams: the whole compressed array is the
        // code-length header. Report the full source size consumed, matching the caller's contract.
        uint8_t fill = syms[0];
        for (size_t i = 0; i < outputSize; i++) output[i] = fill;
        return (int)srcSize;
    }

    NewHuffLut lut;
    if (!HuffMakeLut(CodePrefixOrg(), codePrefix, lut, syms))
        return -1;

    NewHuffLut rev;
    ReverseBitsArray2048(lut.Bits2Len, rev.Bits2Len);
    ReverseBitsArray2048(lut.Bits2Sym, rev.Bits2Sym);

    if (type == 1) {
        if (sp + 3 > srcEnd) return -1;
        int splitMid = src[sp] | (src[sp + 1] << 8);
        sp += 2;
        HuffReader hr;
        hr.B = src; hr.N = srcLen; hr.Out = output;
        hr.OutOff = 0;
        hr.OutEnd = outputSize;
        hr.Src = sp;
        hr.SrcEnd = srcEnd;
        hr.SrcMidOrg = sp + splitMid;
        hr.SrcMid = sp + splitMid;
        if (!DecodeBytesCore(hr, rev)) return -1;
    } else {
        if (sp + 6 > srcEnd) return -1;
        size_t halfOut = (outputSize + 1) >> 1;
        size_t splitMid = (size_t)(src[sp] | (src[sp + 1] << 8) | (src[sp + 2] << 16));
        sp += 3;
        if (splitMid > srcEnd - sp) return -1;
        size_t srcMid = sp + splitMid;
        size_t splitLeft = (size_t)(src[sp] | (src[sp + 1] << 8));
        sp += 2;
        if (srcMid - sp < splitLeft + 2 || srcEnd - srcMid < 3) return -1;
        size_t splitRight = (size_t)(src[srcMid] | (src[srcMid + 1] << 8));
        if (srcEnd - (srcMid + 2) < splitRight + 2) return -1;

        HuffReader hr1;
        hr1.B = src; hr1.N = srcLen; hr1.Out = output;
        hr1.OutOff = 0;
        hr1.OutEnd = halfOut;
        hr1.Src = sp;
        hr1.SrcEnd = srcMid;
        hr1.SrcMidOrg = sp + splitLeft;
        hr1.SrcMid = sp + splitLeft;
        if (!DecodeBytesCore(hr1, rev)) return -1;

        HuffReader hr2;
        hr2.B = src; hr2.N = srcLen; hr2.Out = output;
        hr2.OutOff = halfOut;
        hr2.OutEnd = outputSize;
        hr2.Src = srcMid + 2;
        hr2.SrcEnd = srcEnd;
        hr2.SrcMidOrg = srcMid + 2 + splitRight;
        hr2.SrcMid = srcMid + 2 + splitRight;
        if (!DecodeBytesCore(hr2, rev)) return -1;
    }
    return (int)srcSize;
}

// ===============================================================================================
//  Kraken_DecodeBytes  (dispatcher) — returns srcUsed, or -1 malformed / -2 unsupported type
// ===============================================================================================
inline int DecodeBytes(const uint8_t* src, size_t srcLen, size_t sp, size_t srcEnd, size_t outputCap,
                       std::vector<uint8_t>& output, size_t& decodedSize) {
    output.clear();
    decodedSize = 0;
    size_t srcOrg = sp;

    if (srcEnd - sp < 2)
        return -1;

    int chunkType = (src[sp] >> 4) & 0x7;
    size_t srcSize, dstSize;

    if (chunkType == 0) {
        if (src[sp] >= 0x80) {
            srcSize = ((size_t)(src[sp] << 8) | src[sp + 1]) & 0xFFF; // memcpy-short, 12-bit length
            sp += 2;
        } else {
            if (srcEnd - sp < 3) return -1;
            srcSize = ((size_t)src[sp] << 16) | ((size_t)src[sp + 1] << 8) | src[sp + 2];
            if ((srcSize & ~(size_t)0x3FFFF) != 0) return -1;
            sp += 3;
        }
        if (srcSize > outputCap || srcEnd - sp < srcSize) return -1;
        output.resize(srcSize);
        memcpy(output.data(), src + sp, srcSize);
        decodedSize = srcSize;
        return (int)(sp + srcSize - srcOrg);
    }

    // Entropy modes: the first bytes carry src_size + dst_size.
    if (src[sp] >= 0x80) {
        if (srcEnd - sp < 3) return -1;
        uint32_t bits = (uint32_t)((src[sp] << 16) | (src[sp + 1] << 8) | src[sp + 2]);
        srcSize = bits & 0x3FF;
        dstSize = srcSize + ((bits >> 10) & 0x3FF) + 1;
        sp += 3;
    } else {
        if (srcEnd - sp < 5) return -1;
        uint32_t bits = ((uint32_t)src[sp + 1] << 24) | ((uint32_t)src[sp + 2] << 16) |
                        ((uint32_t)src[sp + 3] << 8) | src[sp + 4];
        srcSize = bits & 0x3FFFF;
        dstSize = (((bits >> 18) | ((uint32_t)src[sp] << 14)) & 0x3FFFF) + 1;
        if (srcSize >= dstSize) return -1;
        sp += 5;
    }
    if (srcEnd - sp < srcSize || dstSize > outputCap) return -1;

    output.resize(dstSize);
    int used;
    switch (chunkType) {
        case 2:
        case 4:
            used = DecodeBytesType12(src, srcLen, sp, srcSize, output.data(), dstSize, chunkType >> 1);
            break;
        default:
            // 1 (TANS), 3 (RLE), 5 (recursive/multi-array): not emitted by the supported nwonly lvl-7 path.
            return -2;
    }
    if ((size_t)used != srcSize) return -1;
    decodedSize = dstSize;
    return (int)(sp + srcSize - srcOrg);
}

// ===============================================================================================
//  Kraken_UnpackOffsets  (dual meet-in-the-middle bit reader, traditional + scaled offsets,
//                         in-band OR excess-substream length escapes)
// ===============================================================================================
inline void CombineScaledOffsets(std::vector<int32_t>& offs, int count, int scale, const std::vector<uint8_t>& extra) {
    for (int i = 0; i < count; i++)
        offs[i] = (int8_t)extra[i] - offs[i] * scale;
}

inline bool UnpackOffsets(const uint8_t* src, size_t srcLen, size_t bsBegin, size_t bsEnd,
                          bool excessFlag, size_t excessCount,
                          const std::vector<uint8_t>& packedOffs, int offsCount, int offsScaling,
                          const std::vector<uint8_t>& packedOffsExtra,
                          const std::vector<uint8_t>& packedLitLen, int lenCount,
                          std::vector<int32_t>& offsStream, std::vector<int32_t>& lenStream) {
    RefBitReader a = RefBitReader::Forward(src, srcLen, bsBegin, bsEnd);
    RefBitReader b = RefBitReader::Backward(src, srcLen, bsBegin, bsEnd);

    int u32LenStreamSize = 0;
    if (!excessFlag) {
        if (b.Bits < 0x2000) return false;
        int nn = 31 - Bsr(b.Bits);
        b.BitPos += nn; b.Bits <<= nn; b.RefillB();
        nn++;
        u32LenStreamSize = (int)((b.Bits >> (32 - nn)) - 1);
    } else {
        for (int q = 0; q < lenCount; q++)
            if (packedLitLen[q] == 255) u32LenStreamSize++;
    }

    offsStream.resize(offsCount);
    lenStream.resize(lenCount);

    if (offsScaling == 0) {
        int i = 0;
        while (i < offsCount) {
            offsStream[i] = -(int)a.ReadDistance(packedOffs[i]); i++;
            if (i >= offsCount) break;
            offsStream[i] = -(int)b.ReadDistanceB(packedOffs[i]); i++;
        }
    } else {
        int i = 0;
        while (i < offsCount) {
            uint32_t cmd = packedOffs[i];
            if ((cmd >> 3) > 26) return false;
            uint32_t off = ((8u + (cmd & 7)) << (int)(cmd >> 3)) | a.ReadMoreThan24Bits((int)(cmd >> 3));
            offsStream[i] = 8 - (int)off; i++;
            if (i >= offsCount) break;
            cmd = packedOffs[i];
            if ((cmd >> 3) > 26) return false;
            off = ((8u + (cmd & 7)) << (int)(cmd >> 3)) | b.ReadMoreThan24BitsB((int)(cmd >> 3));
            offsStream[i] = 8 - (int)off; i++;
        }
        if (offsScaling != 1)
            CombineScaledOffsets(offsStream, offsCount, offsScaling, packedOffsExtra);
    }

    if (u32LenStreamSize > 512)
        return false;
    std::vector<uint32_t> u32(u32LenStreamSize);

    if (excessFlag) {
        // The length-escape u32 values live in a SEPARATE dual bitstream over the trailing
        // excess substream [bsEnd, bsEnd+excessCount), read with the same fwd/bwd alternation.
        RefBitReader ea = RefBitReader::Forward(src, srcLen, bsEnd, bsEnd + excessCount);
        RefBitReader eb = RefBitReader::Backward(src, srcLen, bsEnd, bsEnd + excessCount);
        int i = 0;
        for (; i + 1 < u32LenStreamSize; i += 2) {
            if (!ea.ReadLength(&u32[i])) return false;
            if (!eb.ReadLengthB(&u32[i + 1])) return false;
        }
        if (i < u32LenStreamSize) {
            if (!ea.ReadLength(&u32[i])) return false;
        }
        // The excess seam is allowed to differ; only the main bitstream seam is asserted.
    } else {
        int i = 0;
        for (; i + 1 < u32LenStreamSize; i += 2) {
            if (!a.ReadLength(&u32[i])) return false;
            if (!b.ReadLengthB(&u32[i + 1])) return false;
        }
        if (i < u32LenStreamSize) {
            if (!a.ReadLength(&u32[i])) return false;
        }
    }

    size_t aSeam = a.P - ((24 - a.BitPos) >> 3);
    size_t bSeam = b.P + ((24 - b.BitPos) >> 3);
    if (aSeam != bSeam && !excessFlag)
        return false;

    int u = 0;
    for (int i = 0; i < lenCount; i++) {
        uint32_t v = packedLitLen[i];
        if (v == 255) {
            if (u >= u32LenStreamSize) return false;
            v = u32[u++] + 255;
        }
        lenStream[i] = (int)v + 3;
    }
    return u == u32LenStreamSize;
}

// ===============================================================================================
//  Kraken_ReadLzTable  (+ the seed copy, the excess framing, and the multi-table offset mode)
// ===============================================================================================
inline int ReadLzTable(const uint8_t* src, size_t srcLen, size_t& sp, size_t srcEnd,
                       uint8_t* dst, size_t dstStart, size_t dstSize, size_t offset, LzTable& lzt) {
    // Seeded chunk: the first 8 output bytes are a raw COPY_64 seed.
    if (offset == 0) {
        if (srcEnd - sp < SeedSize)
            return -1;
        memcpy(dst + dstStart, src + sp, SeedSize);
        sp += SeedSize;
    }

    // Excess framing: encoded chunks set the post-seed control byte's 0x80 bit.
    bool excessFlag = false;
    size_t excessCount = 0;
    if (sp < srcEnd && (src[sp] & 0x80) != 0) {
        uint8_t flag = src[sp++];
        if ((flag & 0xC0) != 0x80)
            return -1; // reserved flag bit set
        excessFlag = true;
        excessCount = flag & 0x3F;
        if (excessCount > 0x1F) {
            if (sp >= srcEnd)
                return -1; // truncated excess byte count
            excessCount += (size_t)src[sp++] * 0x20; // continuation byte
        }
        srcEnd -= excessCount; // trailing excess substream lives at [srcEnd, srcEnd+excessCount)
        if (srcEnd < sp)
            return -1;
    }

    // Lit stream (bounded by dst_size).
    std::vector<uint8_t> tmp;
    size_t decCount;
    int n = DecodeBytes(src, srcLen, sp, srcEnd, dstSize, tmp, decCount);
    if (n < 0) return n;
    sp += n;
    lzt.LitStream = std::move(tmp); lzt.LitStreamSize = decCount;

    // Command stream (bounded by dst_size).
    n = DecodeBytes(src, srcLen, sp, srcEnd, dstSize, tmp, decCount);
    if (n < 0) return n;
    sp += n;
    lzt.CmdStream = std::move(tmp); lzt.CmdStreamSize = decCount;

    if (srcEnd - sp < 3)
        return -1;

    int offsScaling = 0;
    std::vector<uint8_t> packedOffsExtra;
    std::vector<uint8_t> packedOffs;
    size_t offsCount;

    if ((src[sp] & 0x80) != 0) {
        // Distances coded with two tables.
        offsScaling = src[sp] - 127;
        sp++;
        n = DecodeBytes(src, srcLen, sp, srcEnd, lzt.CmdStreamSize, packedOffs, decCount);
        if (n < 0) return n;
        sp += n;
        offsCount = decCount;
        if (offsScaling != 1) {
            n = DecodeBytes(src, srcLen, sp, srcEnd, offsCount, tmp, decCount);
            if (n < 0) return n;
            sp += n;
            packedOffsExtra = std::move(tmp);
            if (decCount != offsCount) return -1;
        }
    } else {
        n = DecodeBytes(src, srcLen, sp, srcEnd, lzt.CmdStreamSize, packedOffs, decCount);
        if (n < 0) return n;
        sp += n;
        offsCount = decCount;
    }
    lzt.OffsStreamSize = offsCount;

    // Packed litlen stream (bounded by dst_size / 4).
    std::vector<uint8_t> packedLitLen;
    size_t lenCount;
    n = DecodeBytes(src, srcLen, sp, srcEnd, dstSize >> 2, packedLitLen, decCount);
    if (n < 0) return n;
    sp += n;
    lenCount = decCount;
    lzt.LenStreamSize = lenCount;

    return UnpackOffsets(src, srcLen, sp, srcEnd, excessFlag, excessCount,
                         packedOffs, (int)offsCount, offsScaling, packedOffsExtra,
                         packedLitLen, (int)lenCount, lzt.OffsStream, lzt.LenStream)
        ? (int)sp
        : -1;
}

// ===============================================================================================
//  DecodeChunk — one newLZ chunk
// ===============================================================================================
inline Status DecodeChunk(const uint8_t* src, size_t srcLen, size_t srcStart, size_t srcLenChunk,
                          uint8_t* dst, size_t dstBufLen, size_t dstStart, size_t dstSize,
                          bool withSeed, int literalMode) {
    if (dstSize <= 0 || dstStart + dstSize > dstBufLen || srcStart + srcLenChunk > srcLen)
        return Status::Malformed;

    size_t srcEnd = srcStart + srcLenChunk;
    size_t sp = srcStart;
    size_t offset = withSeed ? 0 : dstStart; // "offset" = dst - dst_start (0 only for the seeded chunk)

    LzTable table;
    int rc = ReadLzTable(src, srcLen, sp, srcEnd, dst, dstStart, dstSize, offset, table);
    if (rc < 0)
        return rc == -2 ? Status::UnsupportedEntropy : Status::Malformed;

    bool ok = ProcessLzRuns(literalMode, dst, dstStart, dstSize, offset, table);
    return ok ? Status::Success : Status::Malformed;
}

// ===============================================================================================
//  DecodeBareEntropyBlock — a single Kraken_DecodeBytes array, no seed/LZ/back-references
// ===============================================================================================
inline Status DecodeBareEntropyBlock(const uint8_t* src, size_t srcLen, size_t srcStart, size_t srcLenChunk,
                                     uint8_t* outBuf, size_t outBufLen, size_t dstStart, size_t dstLen) {
    if (srcStart + srcLenChunk > srcLen || dstStart + dstLen > outBufLen)
        return Status::Malformed;
    std::vector<uint8_t> dec;
    size_t decCount = 0;
    int n = DecodeBytes(src, srcLen, srcStart, srcStart + srcLenChunk, dstLen, dec, decCount);
    if (n < 0)
        return n == -2 ? Status::UnsupportedEntropy : Status::Malformed;
    if ((size_t)n != srcLenChunk || decCount != dstLen)
        return Status::Malformed;
    memcpy(outBuf + dstStart, dec.data(), dstLen);
    return Status::Success;
}

// ===============================================================================================
//  DecodeSubChunk — verbatim copy, newLZ, or bare entropy
//  `srcTotalLen` is the whole payload buffer length (for bounds); `srcLen` is this sub-chunk's
//  compressed length (the span it occupies at `srcStart`).
// ===============================================================================================
inline Status DecodeSubChunk(const uint8_t* src, size_t srcTotalLen, size_t srcLen, size_t srcStart,
                             uint8_t* outBuf, size_t outBufLen, size_t dstStart, size_t dstLen,
                             bool lzEnable, bool restart, int literalMode) {
    if (srcStart + srcLen > srcTotalLen || srcStart + dstLen > outBufLen)
        return Status::Malformed;
    if (srcLen == dstLen) {
        memcpy(outBuf + dstStart, src + srcStart, dstLen);
        return Status::Success;
    }
    return lzEnable
        ? DecodeChunk(src, srcTotalLen, srcStart, srcLen, outBuf, outBufLen, dstStart, dstLen, restart, literalMode)
        : DecodeBareEntropyBlock(src, srcTotalLen, srcStart, srcLen, outBuf, outBufLen, dstStart, dstLen);
}

} // namespace detail

// ===============================================================================================
//  Public entry point
// ===============================================================================================
// Decodes a whole PFS block (the section-7 payload) into `out` (sized to the block's exact
// uncompressed length). `flags` is the block's on-disk boundary flag byte; `firstChunkComp` is the
// first sub-chunk's compressed size (from the boundary size hint) and is only consulted when the
// block spans two sub-chunks (its uncompressed size exceeds one 128 KiB chunk). A two-chunk block's
// sub-chunks have INDEPENDENT types — each is newLZ or a bare-entropy Kraken_DecodeBytes array
// selected by `flags` (chunk0: bit 0x02; chunk1: bit 0x20) — so they are decoded separately, the
// second seedless and able to back-reference the first.
inline Status DecodeBlock(const uint8_t* payload, size_t payloadLen, int flags, size_t firstChunkComp,
                          uint8_t* out, size_t outLen) {
    using namespace detail;

    if (outLen <= 0)
        return payloadLen == 0 ? Status::Success : Status::Malformed;

    // Sub-chunk geometry. The size hint carries sub-chunk 0's compressed length for every block,
    // so both sub-chunks are located the same way whether or not the block is split.
    size_t chunk0Dst = outLen < ChunkMax ? outLen : ChunkMax;
    size_t chunk1Dst = outLen - chunk0Dst;
    size_t chunk0Comp = chunk1Dst == 0 ? payloadLen : firstChunkComp;
    if (chunk0Comp <= 0 || chunk0Comp > payloadLen)
        return Status::Malformed;
    size_t chunk1Comp = payloadLen - chunk0Comp;
    if (chunk1Dst == 0 && chunk1Comp != 0)
        return Status::Malformed;

    // DecodeSubChunk takes the whole-payload length (for bounds) plus the sub-chunk's own
    // compressed length (the span it occupies). Passing payloadLen as the sub-chunk length would
    // let DecodeChunk's srcEnd run past the sub-chunk into the next one.
    Status st = DecodeSubChunk(payload, payloadLen, chunk0Comp, 0, out, outLen, 0, chunk0Dst,
                               (flags & Chunk0NewLzBit) != 0,
                               /*restart=*/true,
                               (flags & Chunk0SubLitBit) != 0 ? 0 : 1);
    if (st != Status::Success)
        return st;

    if (chunk1Dst > 0) {
        // Sub-chunk 1 normally continues the same output window, so a newLZ sub-chunk 1 may
        // back-reference sub-chunk 0's bytes; the restart bit instead makes it decode as its own
        // window at position 0, with its own seed and no back-references.
        st = DecodeSubChunk(payload, payloadLen, chunk1Comp, chunk0Comp, out, outLen, chunk0Dst, chunk1Dst,
                            (flags & Chunk1NewLzBit) != 0,
                            (flags & Chunk1RestartBit) != 0,
                            (flags & Chunk1SubLitBit) != 0 ? 0 : 1);
        if (st != Status::Success)
            return st;
    }

    return st;
}

} // namespace kraken