// ---------------- runtime extraction of the FPS counter font from the game's PAK ----------------
// Extracts the 22 glyphs ('0'-'9', 'F', 'P', 'S' for the counter; 'A' 'B' 'D' 'E' 'M' 'O' 'T' 'V' '.' for the version
// line) of GeekSpeak_Outline4K at runtime from the game's archives\4ktextures_essentialui.pak so no game art is embedded
// in the fix:
//   - parses the IGA v0x0B archive header and locates the entry ending with "fonts/GeekSpeak_Outline4K.igz";
//   - decompresses only the 0x8000-byte raw LZMA1 blocks (u16 packed size, 5 property bytes, stream) covering the
//     IGZ header and the first 320 rows of its third section (1024x3638 RGBA8 atlas);
//   - crops the 22 glyph cells into a 1147x106 luminance+alpha strip and validates it against an FNV-1a 64-bit hash.
// If the archive cannot be read or the extracted strip hash does not match, the FPS counter is disabled rather than
// falling back to another font. Uses the shared IGA/LZMA1 reader in iga_pak.h.
#pragma once
#include "iga_pak.h"

struct HudGlyphInfo { char ch; unsigned short x, w, h; float step, kernLeft, kernRight; };
struct HudKernPair { char first, second; float amount; };

#define HUD_FONT_W 1147
#define HUD_FONT_H 106
#define HUD_GLYPH_COUNT 22
#define HUD_SPACE_STEP 33.0f
#define HUD_SPACE_KERN -4.0f
#define HUD_KERN_AMOUNT 1.0f
static const HudGlyphInfo HUD_GLYPHS[HUD_GLYPH_COUNT] = {
    { '0', 0, 58, 106, 58.0f, -4.0f, 0.0f },
    { '1', 58, 36, 106, 36.0f, -4.0f, 0.0f },
    { '2', 94, 51, 106, 51.0f, -4.0f, 0.0f },
    { '3', 145, 54, 106, 54.0f, -4.0f, 0.0f },
    { '4', 199, 60, 106, 60.0f, -5.5f, 0.0f },
    { '5', 259, 52, 106, 52.0f, -4.0f, 0.0f },
    { '6', 311, 54, 106, 54.0f, -4.0f, 0.0f },
    { '7', 365, 49, 106, 49.0f, -4.0f, -1.5f },
    { '8', 414, 54, 106, 54.0f, -4.0f, 0.0f },
    { '9', 468, 48, 106, 48.0f, -4.0f, 0.0f },
    { 'F', 516, 48, 106, 48.0f, -4.0f, 0.0f },
    { 'P', 564, 56, 106, 56.0f, -4.0f, 0.0f },
    { 'S', 620, 54, 106, 54.0f, -4.0f, 0.0f },
    // (the version line on the start screen)
    { 'A', 674, 53, 106, 53.0f, -4.0f, 0.0f },
    { 'B', 727, 57, 106, 57.0f, -4.0f, 0.0f },
    { 'D', 784, 58, 106, 58.0f, -4.0f, 0.0f },
    { 'E', 842, 50, 106, 50.0f, -4.0f, 0.0f },
    { 'M', 892, 65, 106, 65.0f, -4.0f, 0.0f },
    { 'O', 957, 65, 106, 65.0f, -4.0f, 0.0f },
    { 'T', 1022, 46, 106, 46.0f, -4.0f, 0.0f },
    { 'V', 1068, 52, 106, 52.0f, -4.5f, -0.5f },
    { '.', 1120, 27, 106, 27.0f, -4.0f, 0.0f },
};
static const HudKernPair HUD_KERN_PAIRS[] = {                   // (the font's nonzero pairs between these characters)
    { 'F', 'S', -1.0f }, { 'V', 'O', -2.5f }, { 'F', 'O', -3.0f }, { 'A', 'O', -1.0f }, { 'O', 'A', -1.0f },
    { 'T', 'A', -6.0f }, { 'A', 'T', -4.0f }, { 'P', 'O', -1.5f }, { 'V', 'S', -1.0f }, { 'T', 'T', 2.0f },
    { 'D', '.', -5.0f }, { 'A', 'V', -4.0f }, { 'V', 'A', -1.5f }, { 'O', '.', -4.0f }, { 'P', 'A', -2.5f },
    { 'A', 'B', -2.5f }, { 'A', 'P', -2.5f }, { 'D', 'A', -2.5f }, { 'A', 'D', -2.5f }, { 'D', 'T', -4.0f },
    { 'F', 'T', 1.0f }, { 'P', '.', -14.0f }, { 'B', 'T', -4.0f }, { 'O', 'T', -4.0f }, { 'T', 'O', -5.0f },
    { 'S', 'T', -4.0f }, { 'T', 'S', -4.0f }, { 'V', '.', -10.0f }, { 'A', 'E', -2.5f }, { 'T', 'V', 2.0f },
    { 'V', 'T', 2.0f }, { 'T', '.', -8.0f }, { 'F', 'A', -2.5f }, { 'A', 'F', -2.5f }, { 'F', '.', -6.0f },
    { 0, 0, 0.0f },
};
static unsigned char* g_hudFontLA = nullptr;                    // HUD_FONT_H rows of HUD_FONT_W (luminance, alpha)

namespace HudFontPak {

// ---- the 22 cells in the font's picture (GeekSpeak_Outline4K: its texture rectangles x 1024 x 3638, rounded)
struct CellSource { unsigned short sx, sy; };
static const CellSource kCells[HUD_GLYPH_COUNT] = {
    /* '0' */ { 771, 0 },   /* '1' */ { 830, 0 },   /* '2' */ { 867, 0 },   /* '3' */ { 919, 0 },   /* '4' */ { 0, 107 },   /* '5' */ { 61, 107 },
    /* '6' */ { 114, 107 }, /* '7' */ { 169, 107 }, /* '8' */ { 219, 107 }, /* '9' */ { 274, 107 }, /* 'F' */ { 797, 107 },
    /* 'P' */ { 334, 214 }, /* 'S' */ { 512, 214 },
    /* 'A' */ { 519, 107 }, /* 'B' */ { 573, 107 }, /* 'D' */ { 687, 107 }, /* 'E' */ { 746, 107 }, /* 'M' */ { 146, 214 }, /* 'O' */ { 268, 214 },
    /* 'T' */ { 567, 214 }, /* 'V' */ { 667, 214 }, /* '.' */ { 690, 0 },
};
static const int kPicW = 1024, kPicH = 3638;
static const unsigned long long kStripHash = 0xe9ac58102c709377ull;   // expected FNV-1a 64-bit hash of the 1147x106 strip

static unsigned long long Fnv64(const unsigned char* p, size_t n) {
    unsigned long long h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

// The game font's strip (HUD_FONT_W x 106, luminance + alpha) from the pak at `path`, or nullptr + why.
static unsigned char* StripFromPak(const wchar_t* path, int* blocksUsed, char* why, size_t whySize) {
    IgaPak::Pak pak;
    if (!IgaPak::Open(path, pak, why, whySize) || !IgaPak::FindFile(pak, "fonts/GeekSpeak_Outline4K.igz", why, whySize)) return nullptr;
    int rows = 0;                                                    // the picture rows the cells reach
    for (int i = 0; i < HUD_GLYPH_COUNT; i++)
        if (kCells[i].sy + HUD_GLYPHS[i].h > rows) rows = kCells[i].sy + HUD_GLYPHS[i].h;
    unsigned char first[IgaPak::kBlock];
    size_t got = 0;
    if (!IgaPak::ReadBlock(pak, 0, first, &got) || got < 0x40) { sprintf_s(why, whySize, "its first block doesn't unpack"); return nullptr; }
    unsigned section[4];
    memcpy(section, first + 0x10 + 2 * 16, 16);                      // the third section: (16, 0x20000, offset, size)
    const size_t picAt = section[2];
    if (memcmp(first, "\x01ZGI", 4) != 0 || section[3] != (unsigned)(kPicW * kPicH * 4 + 256 * 587 * 4) ||
        picAt + (size_t)kPicW * kPicH * 4 > pak.length) {
        sprintf_s(why, whySize, "the font file isn't the one known (section %u bytes at %u)", section[3], section[2]);
        return nullptr;
    }
    const unsigned lastBlock = (unsigned)((picAt + (size_t)rows * kPicW * 4 - 1) / IgaPak::kBlock);
    unsigned char* blocks = (unsigned char*)malloc((size_t)(lastBlock + 1) * IgaPak::kBlock);
    if (!blocks) { sprintf_s(why, whySize, "out of memory"); return nullptr; }
    memcpy(blocks, first, got);
    for (unsigned b = (unsigned)(picAt / IgaPak::kBlock); b <= lastBlock; b++)
        if (b && !IgaPak::ReadBlock(pak, b, blocks + (size_t)b * IgaPak::kBlock, &got)) {
            sprintf_s(why, whySize, "block %u doesn't unpack", b);
            free(blocks);
            return nullptr;
        }
    unsigned char* strip = (unsigned char*)calloc((size_t)HUD_FONT_W * HUD_FONT_H, 2);
    bool grey = true;
    if (strip)
        for (int i = 0; i < HUD_GLYPH_COUNT; i++) {
            const HudGlyphInfo& g = HUD_GLYPHS[i];
            for (int y = 0; y < g.h; y++)
                for (int x = 0; x < g.w; x++) {
                    const unsigned char* px = blocks + picAt + ((size_t)(kCells[i].sy + y) * kPicW + kCells[i].sx + x) * 4;
                    if (px[0] != px[1] || px[1] != px[2]) grey = false;
                    unsigned char* o = strip + ((size_t)y * HUD_FONT_W + g.x + x) * 2;
                    o[0] = px[0];
                    o[1] = px[3];
                }
        }
    free(blocks);
    *blocksUsed = (int)(lastBlock + 1 - picAt / IgaPak::kBlock) + (picAt >= IgaPak::kBlock ? 1 : 0);
    if (!strip) { sprintf_s(why, whySize, "out of memory"); return nullptr; }
    const unsigned long long hash = Fnv64(strip, (size_t)HUD_FONT_W * HUD_FONT_H * 2);
    if (!grey || hash != kStripHash) {
        sprintf_s(why, whySize, "its characters aren't the known ones (%s, hash %016llx)", grey ? "grey" : "not grey", hash);
        free(strip);
        return nullptr;
    }
    return strip;
}

}  // namespace HudFontPak

// Once: the game's font from the installed game's pak (`pak` = the archive's path). False = no counter (`note` says why).
static bool HudFontLoad(const wchar_t* pak, char* note, size_t noteSize) {
    static bool tried = false;
    if (tried) return g_hudFontLA != nullptr;
    tried = true;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    char why[160] = "";
    int blocks = 0;
    g_hudFontLA = HudFontPak::StripFromPak(pak, &blocks, why, sizeof(why));
    QueryPerformanceCounter(&t1);
    const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
    if (g_hudFontLA)
        sprintf_s(note, noteSize, "the game's own (GeekSpeak_Outline4K from the pak, %d blocks unpacked, %.1f ms)", blocks, ms);
    else
        sprintf_s(note, noteSize, "NOT READ, NO FPS COUNTER: archives\\4ktextures_essentialui.pak: %s", why);
    return g_hudFontLA != nullptr;
}
