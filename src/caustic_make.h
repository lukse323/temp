// Standalone BC7 caustic sheet synthesizer (no D3D dependency).
// Decodes mip 0 of the game's causticAmbient32 texture (DXT1 2048x1024, 8x4 grid of 256x256 cells, 32-frame loop,
// cell i at column i % 8 and row i / 8 from bottom) and interpolates 16*times paired 512x256 patches using DIS
// optical flow and per-pair retime and unsharp-mask equalization tables computed in memory by flow_dis.h.
// Stock box lights sample a 4x4 grid of 512x256 paired patches (cells 2k | 2k+1) at ~12.38 Hz; the synthesized sheet
// places fractional cell positions 2j/times (left) and 2j/times + 1 (right) into a cols x rows grid via 2x cubic
// warping, area downscaling, unsharp masking (sigma=1), per-patch mipmaps (512x256..8x4), and BC7 mode 6 encoding
// (BC7 avoids the frame-to-frame block quantization flicker DXT1 introduces on bright caustic lines).
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>
#include "flow_dis.h"

namespace CausticMake {
typedef unsigned char BYTE;
typedef unsigned short UINT16;
typedef unsigned int UINT;
typedef unsigned int UINT32;
typedef unsigned long long UINT64;

static const UINT kCell = 256, kCells = 32, kGridCols = 8, kGridRows = 4, kBig = 512;

// one DXT1 block -> 16 RGB (0..1)
static void DecodeDxt1(const BYTE* b, float px[16][3]) {
    UINT16 c0 = *(const UINT16*)b, c1 = *(const UINT16*)(b + 2);
    float c[4][3];
    auto rgb = [](UINT16 v, float* o) { o[0] = ((v >> 11) & 31) / 31.0f; o[1] = ((v >> 5) & 63) / 63.0f; o[2] = (v & 31) / 31.0f; };
    rgb(c0, c[0]); rgb(c1, c[1]);
    for (int k = 0; k < 3; k++) {
        if (c0 > c1) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3.0f; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3.0f; }
        else { c[2][k] = (c[0][k] + c[1][k]) / 2.0f; c[3][k] = 0.0f; }
    }
    UINT32 idx = *(const UINT32*)(b + 4);
    for (int i = 0; i < 16; i++) { int ci = (idx >> (2 * i)) & 3; px[i][0] = c[ci][0]; px[i][1] = c[ci][1]; px[i][2] = c[ci][2]; }
}

// ---- BC7 mode 6 (one subset, RGBA endpoints of 7 bits + a p-bit each, 4-bit indices). Alpha stays 255, so both p-bits
// are 1 and the colour endpoints are the odd values 1 .. 255.
static const int kW4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

struct Bits { UINT64 lo = 0, hi = 0; int at = 0;
    void Put(UINT v, int n) { for (int i = 0; i < n; i++, at++) { UINT64 b = (v >> i) & 1; if (at < 64) lo |= b << at; else hi |= b << (at - 64); } } };

static int Odd(float v) { int q = (int)floorf((v - 1.0f) * 0.5f + 0.5f); return q < 0 ? 0 : (q > 127 ? 127 : q); }   // value 2q+1

static void EncodeBc7(const float px[16][3], BYTE* out) {            // px 0..255
    float mean[3] = { 0, 0, 0 };
    for (int i = 0; i < 16; i++) for (int k = 0; k < 3; k++) mean[k] += px[i][k] / 16.0f;
    float cov[6] = { 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < 16; i++) {
        float d[3] = { px[i][0] - mean[0], px[i][1] - mean[1], px[i][2] - mean[2] };
        cov[0] += d[0] * d[0]; cov[1] += d[0] * d[1]; cov[2] += d[0] * d[2]; cov[3] += d[1] * d[1]; cov[4] += d[1] * d[2]; cov[5] += d[2] * d[2];
    }
    float axis[3] = { 0.577f, 0.577f, 0.577f };
    for (int it = 0; it < 8; it++) {
        float n[3] = { cov[0] * axis[0] + cov[1] * axis[1] + cov[2] * axis[2], cov[1] * axis[0] + cov[3] * axis[1] + cov[4] * axis[2],
                       cov[2] * axis[0] + cov[4] * axis[1] + cov[5] * axis[2] };
        float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len < 1e-6f) break;
        for (int k = 0; k < 3; k++) axis[k] = n[k] / len;
    }
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 16; i++) {
        float t = (px[i][0] - mean[0]) * axis[0] + (px[i][1] - mean[1]) * axis[1] + (px[i][2] - mean[2]) * axis[2];
        lo = t < lo ? t : lo; hi = t > hi ? t : hi;
    }
    float e[2][3];
    for (int k = 0; k < 3; k++) { e[0][k] = mean[k] + axis[k] * lo; e[1][k] = mean[k] + axis[k] * hi; }
    int q[2][3], idx[16];
    for (int pass = 0; pass < 3; pass++) {
        for (int s = 0; s < 2; s++) for (int k = 0; k < 3; k++) q[s][k] = Odd(e[s][k]);
        float pal[16][3];
        for (int w = 0; w < 16; w++)
            for (int k = 0; k < 3; k++) {
                int a = 2 * q[0][k] + 1, b = 2 * q[1][k] + 1;
                pal[w][k] = (float)(((64 - kW4[w]) * a + kW4[w] * b + 32) >> 6);
            }
        for (int i = 0; i < 16; i++) {
            int best = 0; float bd = 1e18f;
            for (int w = 0; w < 16; w++) {
                float d = 0;
                for (int k = 0; k < 3; k++) { float x = px[i][k] - pal[w][k]; d += x * x; }
                if (d < bd) { bd = d; best = w; }
            }
            idx[i] = best;
        }
        if (pass == 2) break;
        float aa = 0, ab = 0, bb = 0, ax[3] = { 0, 0, 0 }, bx[3] = { 0, 0, 0 };     // least squares on the chosen shares
        for (int i = 0; i < 16; i++) {
            float t = kW4[idx[i]] / 64.0f, u = 1 - t;
            aa += u * u; ab += u * t; bb += t * t;
            for (int k = 0; k < 3; k++) { ax[k] += u * px[i][k]; bx[k] += t * px[i][k]; }
        }
        float det = aa * bb - ab * ab;
        if (fabsf(det) < 1e-6f) break;
        for (int k = 0; k < 3; k++) { e[0][k] = (ax[k] * bb - bx[k] * ab) / det; e[1][k] = (bx[k] * aa - ax[k] * ab) / det; }
    }
    if (idx[0] >= 8) {                                               // the anchor's top bit is implied 0
        for (int k = 0; k < 3; k++) { int t = q[0][k]; q[0][k] = q[1][k]; q[1][k] = t; }
        for (int i = 0; i < 16; i++) idx[i] = 15 - idx[i];
    }
    Bits b;
    b.Put(1u << 6, 7);
    for (int k = 0; k < 3; k++) { b.Put(q[0][k], 7); b.Put(q[1][k], 7); }
    b.Put(127, 7); b.Put(127, 7);                                   // alpha 255 with the p-bits
    b.Put(1, 1); b.Put(1, 1);
    b.Put(idx[0], 3);
    for (int i = 1; i < 16; i++) b.Put(idx[i], 4);
    memcpy(out, &b.lo, 8); memcpy(out + 8, &b.hi, 8);
}

// OpenCV's cubic weights (a = -0.75)
static inline void CubicW(float t, float* w) {
    const float A = -0.75f;
    float x0 = 1 + t, x1 = t, x2 = 1 - t;
    w[0] = ((A * x0 - 5 * A) * x0 + 8 * A) * x0 - 4 * A;
    w[1] = ((A + 2) * x1 - (A + 3)) * x1 * x1 + 1;
    w[2] = ((A + 2) * x2 - (A + 3)) * x2 * x2 + 1;
    w[3] = 1.0f - w[0] - w[1] - w[2];
}
static inline int Clamp(int v, int n) { return v < 0 ? 0 : (v >= n ? n - 1 : v); }

// a cubic sample of an RGB picture of side n, the border copied (cv2.remap INTER_CUBIC, BORDER_REPLICATE)
static inline void SampleCubic(const float* pic, int n, float x, float y, float* out) {
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float wx[4], wy[4];
    CubicW(x - x0, wx);
    CubicW(y - y0, wy);
    out[0] = out[1] = out[2] = 0;
    for (int j = 0; j < 4; j++) {
        const float* row = pic + (size_t)Clamp(y0 - 1 + j, n) * n * 3;
        float r[3] = { 0, 0, 0 };
        for (int i = 0; i < 4; i++) {
            const float* p = row + Clamp(x0 - 1 + i, n) * 3;
            r[0] += wx[i] * p[0]; r[1] += wx[i] * p[1]; r[2] += wx[i] * p[2];
        }
        out[0] += wy[j] * r[0]; out[1] += wy[j] * r[1]; out[2] += wy[j] * r[2];
    }
}

// a picture of side n scaled up 2x, cubic, edges repeated (cv2.resize INTER_CUBIC); tmp: 2n x n x 3
static void Up2(const float* src, int n, float* tmp, float* dst) {
    const int m = 2 * n;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < m; x++) {
            float f = x * 0.5f - 0.25f; int s = (int)floorf(f); float w[4]; CubicW(f - s, w);
            float o[3] = { 0, 0, 0 };
            for (int i = 0; i < 4; i++) { const float* p = src + ((size_t)y * n + Clamp(s - 1 + i, n)) * 3; for (int c = 0; c < 3; c++) o[c] += w[i] * p[c]; }
            memcpy(tmp + ((size_t)y * m + x) * 3, o, 12);
        }
    for (int y = 0; y < m; y++) {
        float f = y * 0.5f - 0.25f; int s = (int)floorf(f); float w[4]; CubicW(f - s, w);
        for (int x = 0; x < m; x++) {
            float o[3] = { 0, 0, 0 };
            for (int i = 0; i < 4; i++) { const float* p = tmp + ((size_t)Clamp(s - 1 + i, n) * m + x) * 3; for (int c = 0; c < 3; c++) o[c] += w[i] * p[c]; }
            memcpy(dst + ((size_t)y * m + x) * 3, o, 12);
        }
    }
}

// cv2.GaussianBlur(sigma 1): a 9-tap kernel, border reflected (101)
static void Blur1(const float* src, int n, float* tmp, float* dst) {
    float k[9], sum = 0;
    for (int i = 0; i < 9; i++) { float d = (float)(i - 4); k[i] = expf(-0.5f * d * d); sum += k[i]; }
    for (int i = 0; i < 9; i++) k[i] /= sum;
    auto reflect = [n](int v) { if (v < 0) v = -v; if (v >= n) v = 2 * n - 2 - v; return v; };
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float o[3] = { 0, 0, 0 };
            for (int i = 0; i < 9; i++) { const float* p = src + ((size_t)y * n + reflect(x + i - 4)) * 3; for (int c = 0; c < 3; c++) o[c] += k[i] * p[c]; }
            memcpy(tmp + ((size_t)y * n + x) * 3, o, 12);
        }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float o[3] = { 0, 0, 0 };
            for (int i = 0; i < 9; i++) { const float* p = tmp + ((size_t)reflect(y + i - 4) * n + x) * 3; for (int c = 0; c < 3; c++) o[c] += k[i] * p[c]; }
            memcpy(dst + ((size_t)y * n + x) * 3, o, 12);
        }
}

static float Table(const float* t, UINT samples, float u) {
    float f = u * (samples - 1);
    int i = (int)floorf(f);
    if (i < 0) return t[0];
    if (i >= (int)samples - 1) return t[samples - 1];
    return t[i] + (t[i + 1] - t[i]) * (f - i);
}

// pixels: the original's level 0 as stored (DXT1 blocks, 2048 x 1024); motion and retime/sharpen tables are computed in
// memory by flow_dis.h. Returns the new sheet as a whole DDS file (DX10 header, BC7; malloc'd; *size its bytes,
// *levelsOut, *levelAtOut each level's offset after the 148-byte header), or nullptr with why. dxgiFormat goes into the
// header (98 BC7_UNORM, 99 BC7_UNORM_SRGB).
static BYTE* MakeSheet(const BYTE* pixels, UINT pw, UINT ph, UINT times, UINT cols, UINT rows,
                       UINT dxgiFormat, size_t* size, UINT* levelsOut, size_t* levelAtOut, UINT* wOut, UINT* hOut, char* why) {
    const UINT res = 128, samples = 65;
    const float unit = 0.05f;
    if (pw != kGridCols * kCell || ph != kGridRows * kCell) { sprintf_s(why, 160, "the original is %u x %u, not 2048 x 1024", pw, ph); return nullptr; }
    if (cols * rows != 16 * times || cols > 255 || rows > 255) { sprintf_s(why, 160, "a grid of %u x %u does not hold %u pictures", cols, rows, 16 * times); return nullptr; }
    // the 32 cells, RGB 0..1
    const size_t cellFloats = (size_t)kCell * kCell * 3;
    float* cellPix = (float*)malloc(cellFloats * kCells * sizeof(float));
    if (!cellPix) { sprintf_s(why, 160, "no memory"); return nullptr; }
    const UINT bwOrig = pw / 4;
    for (UINT i = 0; i < kCells; i++) {
        UINT col = i % kGridCols, rowStored = kGridRows - 1 - i / kGridCols;
        float* pic = cellPix + cellFloats * i;
        for (UINT by = 0; by < kCell / 4; by++)
            for (UINT bx = 0; bx < kCell / 4; bx++) {
                float px[16][3];
                DecodeDxt1(pixels + ((size_t)(rowStored * kCell / 4 + by) * bwOrig + col * kCell / 4 + bx) * 8, px);
                for (int k = 0; k < 16; k++) memcpy(pic + ((size_t)(by * 4 + k / 4) * kCell + bx * 4 + k % 4) * 3, px[k], 12);
            }
    }
    const UINT PW = 2 * kCell, PH = kCell, W = cols * PW, H = rows * PH;
    UINT levels = 0;
    while (levels < 16 && (PH >> levels) >= 4) levels++;
    size_t levelAt[16], total = 0;
    for (UINT l = 0; l < levels; l++) { levelAt[l] = total; total += (size_t)(W >> l) / 4 * ((H >> l) / 4) * 16; }
    const size_t head = 148;
    BYTE* dds = (BYTE*)calloc(head + total, 1);
    if (!dds) { free(cellPix); sprintf_s(why, 160, "no memory"); return nullptr; }
    const UINT count = 16 * times;
    const float flowScale = (float)res / kBig, flowUnit = unit * 2.0f;          // (stored in px of the 256 px cell)
    unsigned threads = std::thread::hardware_concurrency();
    threads = threads >= 8 ? threads / 4 : 1;               // (a quarter of the logical processors, at most 4:
    if (threads > 4) threads = 4;                           // the game keeps its own)

    // Compute per-pair DIS flow, retime, and sharpen tables in memory across the worker pool
    const size_t cellPx = (size_t)kCell * kCell;
    const size_t bigPx = (size_t)kBig * kBig;
    const size_t pairBytes = (size_t)2 * res * res * 2;
    std::vector<uint8_t> grays(cellPx * kCells);
    std::vector<float> bigLum(bigPx * kCells);
    std::vector<float> realLum(cellPx * kCells);
    std::vector<float> realSharp(kCells);
    std::vector<signed char> flowVec((size_t)kCells * pairBytes);
    std::vector<float> retimeVec((size_t)kCells * samples);
    std::vector<float> sharpenVec((size_t)kCells * samples);
    {
        auto prepCell = [&](unsigned j0) {
#ifdef _WINDOWS_
            if (j0) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // (an extra thread: CPU, disk, memory below the game)
#endif
            std::vector<float> lumCell(cellPx);
            std::vector<float> upTmp((size_t)kBig * kCell);
            for (UINT k = j0; k < kCells; k += threads) {
                const float* rgb = cellPix + cellFloats * k;
                FlowDis::RgbToGray(rgb, (int)cellPx, grays.data() + cellPx * k);
                for (size_t p = 0; p < cellPx; p++)
                    lumCell[p] = (rgb[3 * p] + rgb[3 * p + 1] + rgb[3 * p + 2]) * (1.0f / 3.0f);
                float* bigC = bigLum.data() + bigPx * k;
                float* realC = realLum.data() + cellPx * k;
                FlowDis::Up2Gray(lumCell.data(), (int)kCell, upTmp.data(), bigC);
                for (UINT y = 0; y < kCell; y++)
                    for (UINT x = 0; x < kCell; x++) {
                        float v = 0.25f * (bigC[(size_t)(2 * y) * kBig + 2 * x] +
                                           bigC[(size_t)(2 * y) * kBig + 2 * x + 1] +
                                           bigC[(size_t)(2 * y + 1) * kBig + 2 * x] +
                                           bigC[(size_t)(2 * y + 1) * kBig + 2 * x + 1]);
                        realC[(size_t)y * kCell + x] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                    }
                realSharp[k] = FlowDis::SharpnessGray(realC, (int)kCell);
            }
        };
        std::vector<std::thread> prepPool;
        for (unsigned j = 1; j < threads; j++) prepPool.emplace_back(prepCell, j);
        prepCell(0);
        for (auto& th : prepPool) th.join();

        auto makeFlow = [&](unsigned j0) {
#ifdef _WINDOWS_
            if (j0) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // (an extra thread: CPU, disk, memory below the game)
#endif
            FlowDis::Workspace flowWs;
            FlowDis::CausticTableWorkspace tableWs;
            std::vector<float> flowTmp((size_t)res * res * 2);
            for (UINT k = j0; k < kCells; k += threads) {
                UINT kn = (k + 1) % kCells;
                signed char* fw = flowVec.data() + (size_t)k * pairBytes;
                signed char* bw = fw + (size_t)res * res * 2;
                FlowDis::BuildHudFlowPair(grays.data() + cellPx * k, grays.data() + cellPx * kn,
                                          (int)kCell, (int)res, unit, fw, bw, flowTmp.data(), flowWs);
                FlowDis::ComputeCausticPairTables(
                    bigLum.data() + bigPx * k, bigLum.data() + bigPx * kn,
                    realLum.data() + cellPx * k, realLum.data() + cellPx * kn,
                    realSharp[k], realSharp[kn],
                    fw, bw, (int)kCell, (int)res, unit, (int)samples,
                    retimeVec.data() + (size_t)k * samples, sharpenVec.data() + (size_t)k * samples, tableWs);
            }
        };
        std::vector<std::thread> flowPool;
        for (unsigned j = 1; j < threads; j++) flowPool.emplace_back(makeFlow, j);
        makeFlow(0);
        for (auto& th : flowPool) th.join();
    }
    grays.clear(); grays.shrink_to_fit();
    bigLum.clear(); bigLum.shrink_to_fit();
    realLum.clear(); realLum.shrink_to_fit();
    realSharp.clear(); realSharp.shrink_to_fit();
    const signed char* flowBody = flowVec.data();
    const float* retime = retimeVec.data();
    const float* sharpen = sharpenVec.data();
    volatile bool failed = false;
    auto work = [&](unsigned j0) {
#ifdef _WINDOWS_
        if (j0) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // (an extra thread: CPU, disk, memory below the game)
#endif
        const size_t bigFloats = (size_t)kBig * kBig * 3;
        float* A = (float*)malloc(bigFloats * sizeof(float));
        float* B = (float*)malloc(bigFloats * sizeof(float));
        float* out = (float*)malloc(bigFloats * sizeof(float));
        float* tmp = (float*)malloc(bigFloats * sizeof(float));
        float* half = (float*)malloc(cellFloats * sizeof(float));
        float* soft = (float*)malloc(cellFloats * sizeof(float));
        float* patch = (float*)malloc((size_t)PW * PH * 3 * sizeof(float));
        if (!A || !B || !out || !tmp || !half || !soft || !patch) { failed = true; }
        else for (UINT j = j0; j < count; j += threads) {
            for (int side = 0; side < 2; side++) {
                float p = 2.0f * j / times + side;
                int k = (int)floorf(p);
                float u = p - k;
                k %= (int)kCells;
                const float* pic = A;
                Up2(cellPix + cellFloats * k, kCell, tmp, A);
                float amount = 0.0f;
                if (u > 1e-6f) {
                    float t = Table(retime + (size_t)k * samples, samples, u);
                    amount = Table(sharpen + (size_t)k * samples, samples, u);
                    Up2(cellPix + cellFloats * ((k + 1) % kCells), kCell, tmp, B);
                    const signed char* fw = flowBody + (size_t)k * 2 * res * res * 2;
                    const signed char* bw = fw + (size_t)res * res * 2;
                    for (UINT y = 0; y < kBig; y++) {
                        float fy = (y + 0.5f) * flowScale - 0.5f; int y0 = (int)floorf(fy); float wy = fy - y0;
                        int ya = Clamp(y0, res), yb = Clamp(y0 + 1, res);
                        for (UINT x = 0; x < kBig; x++) {
                            float fx = (x + 0.5f) * flowScale - 0.5f; int x0 = (int)floorf(fx); float wx = fx - x0;
                            int xa = Clamp(x0, res), xb = Clamp(x0 + 1, res);
                            float fwd[2], bwd[2];
                            for (int c = 0; c < 2; c++) {
                                fwd[c] = flowUnit * ((1 - wy) * ((1 - wx) * fw[(ya * res + xa) * 2 + c] + wx * fw[(ya * res + xb) * 2 + c]) +
                                                     wy * ((1 - wx) * fw[(yb * res + xa) * 2 + c] + wx * fw[(yb * res + xb) * 2 + c]));
                                bwd[c] = flowUnit * ((1 - wy) * ((1 - wx) * bw[(ya * res + xa) * 2 + c] + wx * bw[(ya * res + xb) * 2 + c]) +
                                                     wy * ((1 - wx) * bw[(yb * res + xa) * 2 + c] + wx * bw[(yb * res + xb) * 2 + c]));
                            }
                            float fa[3], fb[3];
                            SampleCubic(A, kBig, x + t * bwd[0], y + t * bwd[1], fa);
                            SampleCubic(B, kBig, x + (1 - t) * fwd[0], y + (1 - t) * fwd[1], fb);
                            float* o = out + ((size_t)y * kBig + x) * 3;
                            for (int c = 0; c < 3; c++) o[c] = (1 - t) * fa[c] + t * fb[c];
                        }
                    }
                    pic = out;
                }
                for (UINT y = 0; y < kCell; y++)                    // 2x2 means = cv2 INTER_AREA at exactly half
                    for (UINT x = 0; x < kCell; x++)
                        for (int c = 0; c < 3; c++) {
                            float v = 0.25f * (pic[((size_t)(2 * y) * kBig + 2 * x) * 3 + c] + pic[((size_t)(2 * y) * kBig + 2 * x + 1) * 3 + c] +
                                               pic[((size_t)(2 * y + 1) * kBig + 2 * x) * 3 + c] + pic[((size_t)(2 * y + 1) * kBig + 2 * x + 1) * 3 + c]);
                            half[((size_t)y * kCell + x) * 3 + c] = v < 0 ? 0 : (v > 1 ? 1 : v);
                        }
                if (amount > 0.0f) {
                    Blur1(half, kCell, tmp, soft);
                    for (size_t i = 0; i < cellFloats; i++) { float v = half[i] + amount * (half[i] - soft[i]); half[i] = v < 0 ? 0 : (v > 1 ? 1 : v); }
                }
                for (UINT y = 0; y < kCell; y++) memcpy(patch + ((size_t)y * PW + side * kCell) * 3, half + (size_t)y * kCell * 3, kCell * 12);
            }
            // each level of the patch: BC7 into its place (the picture's row counted from the bottom)
            UINT col = j % cols, rowStored = rows - 1 - j / cols;
            UINT pw2 = PW, ph2 = PH;
            for (UINT l = 0; l < levels; l++) {
                if (l) {
                    UINT nw = pw2 / 2, nh = ph2 / 2;
                    for (UINT y = 0; y < nh; y++)
                        for (UINT x = 0; x < nw; x++)
                            for (int c = 0; c < 3; c++)
                                patch[((size_t)y * nw + x) * 3 + c] = 0.25f * (patch[((size_t)(2 * y) * pw2 + 2 * x) * 3 + c] + patch[((size_t)(2 * y) * pw2 + 2 * x + 1) * 3 + c] +
                                                                               patch[((size_t)(2 * y + 1) * pw2 + 2 * x) * 3 + c] + patch[((size_t)(2 * y + 1) * pw2 + 2 * x + 1) * 3 + c]);
                    pw2 = nw; ph2 = nh;
                }
                UINT bwLevel = (W >> l) / 4;
                BYTE* blocks = dds + head + levelAt[l];
                for (UINT by = 0; by < ph2 / 4; by++)
                    for (UINT bx = 0; bx < pw2 / 4; bx++) {
                        float block[16][3];
                        for (int q = 0; q < 16; q++)
                            for (int c = 0; c < 3; c++) block[q][c] = patch[((size_t)(by * 4 + q / 4) * pw2 + bx * 4 + q % 4) * 3 + c] * 255.0f;
                        EncodeBc7(block, blocks + ((size_t)(rowStored * (ph2 / 4) + by) * bwLevel + col * (pw2 / 4) + bx) * 16);
                    }
            }
        }
        free(A); free(B); free(out); free(tmp); free(half); free(soft); free(patch);
    };
    std::vector<std::thread> pool;
    for (unsigned j = 1; j < threads; j++) pool.emplace_back(work, j);
    work(0);
    for (auto& th : pool) th.join();
    free(cellPix);
    if (failed) { free(dds); sprintf_s(why, 160, "no memory"); return nullptr; }
    UINT32* h = (UINT32*)dds;
    memcpy(dds, "DDS ", 4);
    h[1] = 124; h[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000; h[3] = H; h[4] = W; h[5] = (W / 4) * (H / 4) * 16; h[6] = 0; h[7] = levels;
    h[19] = 32; h[20] = 0x4; memcpy(dds + 84, "DX10", 4);
    h[27] = 0x1000 | 0x8 | 0x400000;
    h[32] = dxgiFormat; h[33] = 3; h[34] = 0; h[35] = 1; h[36] = 0;   // DX10: format, 2D, flags, array 1, alpha mode
    *size = head + total;
    *levelsOut = levels;
    for (UINT l = 0; l < levels; l++) levelAtOut[l] = levelAt[l];
    *wOut = W;
    *hOut = H;
    return dds;
}
}  // namespace CausticMake
