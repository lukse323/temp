// Shared reader for IGA version 0x0B archives (.pak), raw LZMA1 blocks, and IGZ texture mip 0 data.
// Reads only the archive index and name tables into memory, then seeks directly to requested blocks.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace IgaPak {

// Raw LZMA1 stream decoder (5 property bytes followed by packed bytes -> exact outSize bytes).
struct RangeDec {
    const unsigned char* in;
    size_t at, size;
    unsigned range, code;
    bool bad;
    unsigned char Next() {
        if (at < size) return in[at++];
        bad = true;
        return 0;
    }
    void Norm() {
        if (range < (1u << 24)) { range <<= 8; code = (code << 8) | Next(); }
    }
    unsigned Bit(unsigned short* p) {
        const unsigned bound = (range >> 11) * *p;
        unsigned b;
        if (code < bound) { *p = (unsigned short)(*p + ((2048u - *p) >> 5)); range = bound; b = 0; }
        else { *p = (unsigned short)(*p - (*p >> 5)); code -= bound; range -= bound; b = 1; }
        Norm();
        return b;
    }
    unsigned Direct(int bits) {
        unsigned r = 0;
        while (bits-- > 0) {
            range >>= 1;
            unsigned b = 0;
            if (code >= range) { code -= range; b = 1; }
            r = (r << 1) | b;
            Norm();
        }
        return r;
    }
    unsigned Tree(unsigned short* p, int bits) {
        unsigned m = 1;
        for (int i = 0; i < bits; i++) m = (m << 1) | Bit(p + m);
        return m - (1u << bits);
    }
    unsigned Reverse(unsigned short* p, int bits) {
        unsigned m = 1, s = 0;
        for (int i = 0; i < bits; i++) { unsigned b = Bit(p + m); m = (m << 1) | b; s |= b << i; }
        return s;
    }
};

struct LenModel { unsigned short choice, choice2, low[16][8], mid[16][8], high[256]; };
struct Model {
    unsigned short isMatch[12 << 4], isRep[12], isRepG0[12], isRepG1[12], isRepG2[12], isRep0Long[12 << 4];
    unsigned short posSlot[4][64], posDec[1 + 128 - 14], align[16];
    LenModel len, repLen;
};

static unsigned DecodeLen(RangeDec& d, LenModel& m, unsigned posState) {
    if (!d.Bit(&m.choice)) return d.Tree(m.low[posState], 3);
    if (!d.Bit(&m.choice2)) return 8 + d.Tree(m.mid[posState], 3);
    return 16 + d.Tree(m.high, 8);
}

static bool DecodeLzma(const unsigned char* props, const unsigned char* in, size_t inSize, unsigned char* out, size_t outSize) {
    if (props[0] >= 9 * 5 * 5) return false;
    const int lc = props[0] % 9, lp = (props[0] / 9) % 5, pb = props[0] / 45;
    const size_t litCount = (size_t)0x300 << (lc + lp);
    Model* m = (Model*)malloc(sizeof(Model));
    unsigned short* lit = (unsigned short*)malloc(litCount * sizeof(unsigned short));
    if (!m || !lit) { free(m); free(lit); return false; }
    unsigned short* all = (unsigned short*)m;
    for (size_t i = 0; i < sizeof(Model) / sizeof(unsigned short); i++) all[i] = 1024;
    for (size_t i = 0; i < litCount; i++) lit[i] = 1024;
    RangeDec d = { in, 0, inSize, 0xFFFFFFFFu, 0, false };
    bool ok = d.Next() == 0;
    for (int i = 0; i < 4; i++) d.code = (d.code << 8) | d.Next();
    if (d.code == d.range) ok = false;
    unsigned state = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    const unsigned pbMask = (1u << pb) - 1, lpMask = (1u << lp) - 1;
    size_t pos = 0;
    while (ok && pos < outSize && !d.bad) {
        const unsigned posState = (unsigned)pos & pbMask;
        if (!d.Bit(&m->isMatch[(state << 4) + posState])) {
            const unsigned prev = pos ? out[pos - 1] : 0;
            unsigned short* probs = lit + 0x300 * ((((unsigned)pos & lpMask) << lc) + (prev >> (8 - lc)));
            unsigned sym = 1;
            if (state >= 7) {
                if (rep0 >= pos) { ok = false; break; }
                unsigned match = out[pos - rep0 - 1];
                do {
                    const unsigned mb = (match >> 7) & 1;
                    match <<= 1;
                    const unsigned b = d.Bit(&probs[((1 + mb) << 8) + sym]);
                    sym = (sym << 1) | b;
                    if (mb != b) break;
                } while (sym < 0x100);
            }
            while (sym < 0x100) sym = (sym << 1) | d.Bit(&probs[sym]);
            out[pos++] = (unsigned char)sym;
            state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
            continue;
        }
        unsigned len;
        if (d.Bit(&m->isRep[state])) {
            if (pos == 0) { ok = false; break; }
            if (!d.Bit(&m->isRepG0[state])) {
                if (!d.Bit(&m->isRep0Long[(state << 4) + posState])) {
                    if (rep0 >= pos) { ok = false; break; }
                    state = state < 7 ? 9 : 11;
                    out[pos] = out[pos - rep0 - 1];
                    pos++;
                    continue;
                }
            } else {
                unsigned dist;
                if (!d.Bit(&m->isRepG1[state])) dist = rep1;
                else {
                    if (!d.Bit(&m->isRepG2[state])) dist = rep2;
                    else { dist = rep3; rep3 = rep2; }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = DecodeLen(d, m->repLen, posState);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            len = DecodeLen(d, m->len, posState);
            state = state < 7 ? 7 : 10;
            const unsigned slot = d.Tree(m->posSlot[len < 3 ? len : 3], 6);
            if (slot < 4) rep0 = slot;
            else {
                const int direct = (int)(slot >> 1) - 1;
                unsigned dist = (2 | (slot & 1)) << direct;
                if (slot < 14) dist += d.Reverse(m->posDec + dist - slot, direct);
                else dist += (d.Direct(direct - 4) << 4) + d.Reverse(m->align, 4);
                rep0 = dist;
            }
            if (rep0 == 0xFFFFFFFFu) break;
        }
        if (rep0 >= pos) { ok = false; break; }
        for (len += 2; len && pos < outSize; len--, pos++) out[pos] = out[pos - rep0 - 1];
    }
    free(m);
    free(lit);
    return ok && !d.bad && pos == outSize;
}

static const size_t kBlock = 0x8000;

struct Pak {
    HANDLE file = INVALID_HANDLE_VALUE;
    unsigned long long fileSize = 0;
    unsigned char* indexBuf = nullptr;   // bytes [0 .. indexSize): header, ids, file table, block tables
    size_t indexSize = 0;
    unsigned char* namesBuf = nullptr;   // name table bytes
    size_t namesSize = 0;
    unsigned count = 0, sector = 0;
    unsigned largeN = 0, mediumN = 0, smallN = 0;
    size_t filesOff = 0, tablesOff = 0;
    // Active file selection (set by FindFile)
    const unsigned char* table = nullptr;
    int entryBytes = 0;
    unsigned flag = 0;
    unsigned long long offset = 0;
    unsigned length = 0, first = 0;
    bool raw = false;

    ~Pak() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        free(indexBuf);
        free(namesBuf);
    }
    unsigned U32(const unsigned char* base, size_t at) const { unsigned v; memcpy(&v, base + at, 4); return v; }
    unsigned Entry(unsigned i) const {
        if (entryBytes == 1) return table[i];
        if (entryBytes == 2) { unsigned short v; memcpy(&v, table + 2 * (size_t)i, 2); return v; }
        unsigned v; memcpy(&v, table + 4 * (size_t)i, 4); return v;
    }
};

static bool ReadAt(HANDLE f, unsigned long long pos, void* dst, size_t bytes) {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)pos;
    if (!SetFilePointerEx(f, li, nullptr, FILE_BEGIN)) return false;
    unsigned char* out = (unsigned char*)dst;
    size_t done = 0;
    while (done < bytes) {
        DWORD chunk = (bytes - done) > 0x40000000u ? 0x40000000u : (DWORD)(bytes - done);
        DWORD got = 0;
        if (!ReadFile(f, out + done, chunk, &got, nullptr) || got == 0) return false;
        done += got;
    }
    return true;
}

static bool Open(const wchar_t* path, Pak& pak, char* why, size_t whySize) {
    pak.file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pak.file == INVALID_HANDLE_VALUE) { sprintf_s(why, whySize, "can't open it (error %lu)", GetLastError()); return false; }
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(pak.file, &sz) || sz.QuadPart <= 0x38) {
        sprintf_s(why, whySize, "can't read its size (%lld bytes)", (long long)sz.QuadPart);
        return false;
    }
    pak.fileSize = (unsigned long long)sz.QuadPart;
    unsigned char hdr[0x38];
    if (!ReadAt(pak.file, 0, hdr, sizeof(hdr))) { sprintf_s(why, whySize, "can't read header"); return false; }
    if (pak.U32(hdr, 0) != 0x1a414749 || pak.U32(hdr, 4) != 0x0b) {
        sprintf_s(why, whySize, "not an IGA archive of version 0x0B");
        return false;
    }
    pak.count = pak.U32(hdr, 12);
    pak.sector = pak.U32(hdr, 16);
    pak.largeN = pak.U32(hdr, 28);
    pak.mediumN = pak.U32(hdr, 32);
    pak.smallN = pak.U32(hdr, 36);
    unsigned long long namesAt = 0;
    memcpy(&namesAt, hdr + 40, 8);
    unsigned namesSz = pak.U32(hdr, 48);
    pak.filesOff = 0x38 + 4 * (size_t)pak.count;
    pak.tablesOff = pak.filesOff + 16 * (size_t)pak.count;
    const size_t end = pak.tablesOff + 4 * (size_t)pak.largeN + 2 * (size_t)pak.mediumN + pak.smallN;
    if (pak.count == 0 || pak.count > 100000 || !pak.sector || end > pak.fileSize ||
        namesAt >= pak.fileSize || namesSz < 4 * (size_t)pak.count || namesAt + namesSz > pak.fileSize) {
        sprintf_s(why, whySize, "its tables don't fit (%u files)", pak.count);
        return false;
    }
    pak.indexSize = end;
    pak.indexBuf = (unsigned char*)malloc(pak.indexSize);
    pak.namesSize = namesSz;
    pak.namesBuf = (unsigned char*)malloc(pak.namesSize);
    if (!pak.indexBuf || !pak.namesBuf) { sprintf_s(why, whySize, "out of memory"); return false; }
    if (!ReadAt(pak.file, 0, pak.indexBuf, pak.indexSize) || !ReadAt(pak.file, namesAt, pak.namesBuf, pak.namesSize)) {
        sprintf_s(why, whySize, "can't read its tables");
        return false;
    }
    return true;
}

// Find the entry whose long name ends with `tail` (case ignored) and select its block table.
static bool FindFile(Pak& pak, const char* tail, char* why, size_t whySize) {
    const size_t tailLen = strlen(tail);
    unsigned index = pak.count;
    for (unsigned i = 0; i < pak.count && index == pak.count; i++) {
        const size_t at = pak.U32(pak.namesBuf, 4 * (size_t)i);
        if (at >= pak.namesSize) continue;
        const char* name = (const char*)pak.namesBuf + at;
        const size_t len = strnlen(name, pak.namesSize - at);
        if (len >= tailLen && _strnicmp(name + len - tailLen, tail, tailLen) == 0) index = i;
    }
    if (index == pak.count) { sprintf_s(why, whySize, "no file named ..%s in it", tail); return false; }
    pak.offset = pak.U32(pak.indexBuf, pak.filesOff + 16 * (size_t)index);
    pak.length = pak.U32(pak.indexBuf, pak.filesOff + 16 * (size_t)index + 8);
    const unsigned mode = pak.U32(pak.indexBuf, pak.filesOff + 16 * (size_t)index + 12);
    pak.raw = mode == 0xFFFFFFFFu;
    pak.first = mode & 0xFFFFFFu;
    if (pak.raw) {
        if (pak.offset + pak.length > pak.fileSize) { sprintf_s(why, whySize, "the file lies outside it"); return false; }
        return true;
    }
    if ((mode >> 24) != 0x20) { sprintf_s(why, whySize, "the file is packed another way (mode 0x%08x)", mode); return false; }
    const unsigned sectors = (unsigned)(((unsigned long long)pak.length + pak.sector - 1) / pak.sector);
    const unsigned blocks = (unsigned)((pak.length + kBlock - 1) / kBlock);
    unsigned have;
    if (sectors <= 0x7f) { pak.table = pak.indexBuf + pak.tablesOff + 4 * (size_t)pak.largeN + 2 * (size_t)pak.mediumN; pak.entryBytes = 1; pak.flag = 0x80; have = pak.smallN; }
    else if (sectors <= 0x7fff) { pak.table = pak.indexBuf + pak.tablesOff + 4 * (size_t)pak.largeN; pak.entryBytes = 2; pak.flag = 0x8000; have = pak.mediumN; }
    else { pak.table = pak.indexBuf + pak.tablesOff; pak.entryBytes = 4; pak.flag = 0x80000000u; have = pak.largeN; }
    if ((unsigned long long)pak.first + blocks > have) { sprintf_s(why, whySize, "its block table is short"); return false; }
    return true;
}

// Unpack block b of the active file -> out (kBlock bytes, the last one shorter); its size in *got.
static bool ReadBlock(const Pak& pak, unsigned b, unsigned char* out, size_t* got) {
    if ((size_t)b * kBlock >= pak.length) return false;
    const size_t want = pak.length - (size_t)b * kBlock < kBlock ? pak.length - (size_t)b * kBlock : kBlock;
    *got = want;
    if (pak.raw) return ReadAt(pak.file, pak.offset + (unsigned long long)b * kBlock, out, want);
    const unsigned entry = pak.Entry(pak.first + b);
    const unsigned long long at = pak.offset + (unsigned long long)(entry & (pak.flag - 1)) * pak.sector;
    if (!(entry & pak.flag)) {
        if (at + want > pak.fileSize) return false;
        return ReadAt(pak.file, at, out, want);
    }
    if (at + 7 > pak.fileSize) return false;
    unsigned char head[7];
    if (!ReadAt(pak.file, at, head, 7)) return false;
    unsigned short packed = 0;
    memcpy(&packed, head, 2);
    if (at + 7 + packed > pak.fileSize) return false;
    unsigned char* stream = (unsigned char*)malloc(packed ? packed : 1);
    if (!stream) return false;
    bool ok = ReadAt(pak.file, at + 7, stream, packed) && DecodeLzma(head + 2, stream, packed, out, want);
    free(stream);
    return ok;
}

// Read mip 0 (mip0Bytes) from section 2 of a texture .igz inside an open Pak. Returns malloc'd buffer or nullptr.
static unsigned char* ReadIgzMip0(Pak& pak, const char* tail, size_t mip0Bytes, size_t minSectionBytes,
                                  int* blocksOut, char* why, size_t whySize) {
    if (!FindFile(pak, tail, why, whySize)) return nullptr;
    unsigned char block[kBlock];
    size_t got = 0;
    if (!ReadBlock(pak, 0, block, &got) || got < 0x40) { sprintf_s(why, whySize, "its first block doesn't unpack"); return nullptr; }
    unsigned section[4];
    memcpy(section, block + 0x10 + 2 * 16, 16);   // section 2: texture data (align, flags, offset, size)
    const size_t picAt = section[2];
    const size_t picSize = section[3];
    if (memcmp(block, "\x01ZGI", 4) != 0 || picSize < minSectionBytes || picSize < mip0Bytes || picAt + mip0Bytes > pak.length) {
        sprintf_s(why, whySize, "unexpected igz layout (section %zu bytes at %zu)", picSize, picAt);
        return nullptr;
    }
    unsigned char* out = (unsigned char*)malloc(mip0Bytes);
    if (!out) { sprintf_s(why, whySize, "out of memory"); return nullptr; }
    const unsigned firstBlk = (unsigned)(picAt / kBlock);
    const unsigned lastBlk = (unsigned)((picAt + mip0Bytes - 1) / kBlock);
    int unpacked = 1;
    for (unsigned b = firstBlk; b <= lastBlk; b++) {
        if (b != 0) {
            if (!ReadBlock(pak, b, block, &got)) {
                sprintf_s(why, whySize, "block %u doesn't unpack", b);
                free(out);
                return nullptr;
            }
            unpacked++;
        }
        const size_t blkOff = (size_t)b * kBlock;
        const size_t copyStart = blkOff < picAt ? picAt - blkOff : 0;
        const size_t dstOff = blkOff + copyStart - picAt;
        const size_t avail = got - copyStart;
        const size_t rem = mip0Bytes - dstOff;
        const size_t n = avail < rem ? avail : rem;
        memcpy(out + dstOff, block + copyStart, n);
    }
    if (blocksOut) *blocksOut = unpacked;
    return out;
}

}  // namespace IgaPak
