// Standalone DXT5 HUD flipbook synthesizer (no D3D dependency). Decodes the game's original DXT5 sprite sheet,
// computes DIS optical flow in memory via flow_dis.h to generate intermediate frames, builds per-cell mipmaps, and
// encodes the resulting atlas as a complete DXT5 DDS buffer.
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>
#include "flow_dis.h"

namespace SheetMake {
typedef unsigned char BYTE;
typedef unsigned short UINT16;
typedef unsigned int UINT;
typedef unsigned int UINT32;
typedef unsigned long long UINT64;

namespace Dxt {
static void Color565(UINT16 c, float* out) {
    out[0] = ((c >> 11) & 31) * (255.0f / 31.0f); out[1] = ((c >> 5) & 63) * (255.0f / 63.0f); out[2] = (c & 31) * (255.0f / 31.0f);
}
// one DXT5 block -> 16 RGBA (straight alpha, 0..255 floats)
static void Decode(const BYTE* b, float px[16][4]) {
    float a[8];
    a[0] = b[0]; a[1] = b[1];
    if (b[0] > b[1]) for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7.0f;
    else { for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5.0f; a[6] = 0; a[7] = 255; }
    UINT64 bits = 0;
    for (int i = 0; i < 6; i++) bits |= (UINT64)b[2 + i] << (8 * i);
    float c[4][3];
    Color565(*(const UINT16*)(b + 8), c[0]); Color565(*(const UINT16*)(b + 10), c[1]);
    for (int k = 0; k < 3; k++) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3.0f; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3.0f; }
    UINT32 idx = *(const UINT32*)(b + 12);
    for (int i = 0; i < 16; i++) {
        int ci = (idx >> (2 * i)) & 3;
        px[i][0] = c[ci][0]; px[i][1] = c[ci][1]; px[i][2] = c[ci][2];
        px[i][3] = a[(bits >> (3 * i)) & 7];
    }
}
static UINT16 To565(const float* c) {
    int r = (int)(c[0] * 31.0f / 255.0f + 0.5f), g = (int)(c[1] * 63.0f / 255.0f + 0.5f), b = (int)(c[2] * 31.0f / 255.0f + 0.5f);
    r = r < 0 ? 0 : r > 31 ? 31 : r; g = g < 0 ? 0 : g > 63 ? 63 : g; b = b < 0 ? 0 : b > 31 ? 31 : b;
    return (UINT16)((r << 11) | (g << 5) | b);
}
// 16 RGBA (straight, 0..255) -> one DXT5 block. Alpha: min..max, 8 steps. Colour: the principal axis of the pixels that
// show (alpha weighted), its ends as 565, the indices by the nearest of the 4 colours, one least-squares refit.
static void Encode(const float px[16][4], BYTE* out) {
    float amin = 255, amax = 0;
    for (int i = 0; i < 16; i++) { amin = px[i][3] < amin ? px[i][3] : amin; amax = px[i][3] > amax ? px[i][3] : amax; }
    int a0 = (int)(amax + 0.5f), a1 = (int)(amin + 0.5f);
    UINT64 abits = 0;
    if (a0 > a1) {
        float a[8] = { (float)a0, (float)a1 };
        for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7.0f;
        for (int i = 0; i < 16; i++) {
            int best = 0; float bd = 1e9f;
            for (int k = 0; k < 8; k++) { float d = fabsf(px[i][3] - a[k]); if (d < bd) { bd = d; best = k; } }
            abits |= (UINT64)best << (3 * i);
        }
    }
    out[0] = (BYTE)a0; out[1] = (BYTE)a1;
    for (int i = 0; i < 6; i++) out[2 + i] = (BYTE)(abits >> (8 * i));
    // colour
    float w[16], mean[3] = { 0, 0, 0 }, wsum = 0;
    for (int i = 0; i < 16; i++) { w[i] = px[i][3] / 255.0f + 0.002f; wsum += w[i]; for (int k = 0; k < 3; k++) mean[k] += w[i] * px[i][k]; }
    for (int k = 0; k < 3; k++) mean[k] /= wsum;
    float cov[6] = { 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < 16; i++) {
        float d[3] = { px[i][0] - mean[0], px[i][1] - mean[1], px[i][2] - mean[2] };
        cov[0] += w[i] * d[0] * d[0]; cov[1] += w[i] * d[0] * d[1]; cov[2] += w[i] * d[0] * d[2];
        cov[3] += w[i] * d[1] * d[1]; cov[4] += w[i] * d[1] * d[2]; cov[5] += w[i] * d[2] * d[2];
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
        if (px[i][3] < 1.0f) continue;
        float t = (px[i][0] - mean[0]) * axis[0] + (px[i][1] - mean[1]) * axis[1] + (px[i][2] - mean[2]) * axis[2];
        lo = t < lo ? t : lo; hi = t > hi ? t : hi;
    }
    if (lo > hi) lo = hi = 0;
    float e0[3], e1[3];
    for (int k = 0; k < 3; k++) { e0[k] = mean[k] + axis[k] * hi; e1[k] = mean[k] + axis[k] * lo; }
    UINT32 idx = 0;
    UINT16 c0 = 0, c1 = 0;
    for (int pass = 0; pass < 2; pass++) {
        c0 = To565(e0); c1 = To565(e1);
        if (c0 < c1) { UINT16 t = c0; c0 = c1; c1 = t; float tt[3]; memcpy(tt, e0, 12); memcpy(e0, e1, 12); memcpy(e1, tt, 12); }
        float c[4][3];
        Color565(c0, c[0]); Color565(c1, c[1]);
        for (int k = 0; k < 3; k++) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3.0f; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3.0f; }
        idx = 0;
        int chosen[16];
        for (int i = 0; i < 16; i++) {
            int best = 0; float bd = 1e18f;
            if (c0 != c1)
                for (int k = 0; k < 4; k++) {
                    float d = 0;
                    for (int j = 0; j < 3; j++) { float x = px[i][j] - c[k][j]; d += x * x; }
                    if (d < bd) { bd = d; best = k; }
                }
            chosen[i] = best;
            idx |= (UINT32)best << (2 * i);
        }
        if (pass == 1 || c0 == c1) break;
        // least squares: each pixel = (1 - t) e0 + t e1 with t of its index (0, 1, 1/3, 2/3), alpha weighted
        static const float tOf[4] = { 0.0f, 1.0f, 1.0f / 3.0f, 2.0f / 3.0f };
        float aa = 0, ab = 0, bb = 0, ax[3] = { 0, 0, 0 }, bx[3] = { 0, 0, 0 };
        for (int i = 0; i < 16; i++) {
            float t = tOf[chosen[i]], u = 1 - t;
            aa += w[i] * u * u; ab += w[i] * u * t; bb += w[i] * t * t;
            for (int k = 0; k < 3; k++) { ax[k] += w[i] * u * px[i][k]; bx[k] += w[i] * t * px[i][k]; }
        }
        float det = aa * bb - ab * ab;
        if (fabsf(det) < 1e-6f) break;
        for (int k = 0; k < 3; k++) {
            e0[k] = (ax[k] * bb - bx[k] * ab) / det;
            e1[k] = (bx[k] * aa - ax[k] * ab) / det;
        }
    }
    *(UINT16*)(out + 8) = c0; *(UINT16*)(out + 10) = c1; *(UINT32*)(out + 12) = idx;
}
}  // namespace Dxt

// OpenCV's cubic weights (a = -0.75), for the fraction t of the way from tap 1 to tap 2
static inline void CubicW(float t, float* w) {
    const float A = -0.75f;
    float x0 = 1 + t, x1 = t, x2 = 1 - t;
    w[0] = ((A * x0 - 5 * A) * x0 + 8 * A) * x0 - 4 * A;
    w[1] = ((A + 2) * x1 - (A + 3)) * x1 * x1 + 1;
    w[2] = ((A + 2) * x2 - (A + 3)) * x2 * x2 + 1;
    w[3] = 1.0f - w[0] - w[1] - w[2];
}

// a cubic sample of a premultiplied RGBA picture of side n, 0 outside (cv2.remap INTER_CUBIC, BORDER_CONSTANT)
static inline void SampleCubic(const float* pic, int n, float x, float y, float* out) {
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float wx[4], wy[4];
    CubicW(x - x0, wx);
    CubicW(y - y0, wy);
    out[0] = out[1] = out[2] = out[3] = 0;
    if (x0 + 2 < 0 || y0 + 2 < 0 || x0 - 1 >= n || y0 - 1 >= n) return;
    for (int j = 0; j < 4; j++) {
        int yy = y0 - 1 + j;
        if (yy < 0 || yy >= n) continue;
        float r[4] = { 0, 0, 0, 0 };
        const float* row = pic + (size_t)yy * n * 4;
        for (int i = 0; i < 4; i++) {
            int xx = x0 - 1 + i;
            if (xx < 0 || xx >= n) continue;
            const float* p = row + xx * 4;
            r[0] += wx[i] * p[0]; r[1] += wx[i] * p[1]; r[2] += wx[i] * p[2]; r[3] += wx[i] * p[3];
        }
        out[0] += wy[j] * r[0]; out[1] += wy[j] * r[1]; out[2] += wy[j] * r[2]; out[3] += wy[j] * r[3];
    }
}

// a picture of side n scaled up 2x, cubic, edges repeated (cv2.resize INTER_CUBIC); tmp: 2n x n x 4 floats
static void Up2(const float* src, int n, float* tmp, float* dst) {
    const int m = 2 * n;
    for (int y = 0; y < n; y++)                      // across: n rows of m
        for (int x = 0; x < m; x++) {
            float f = x * 0.5f - 0.25f;
            int s = (int)floorf(f);
            float w[4];
            CubicW(f - s, w);
            float o[4] = { 0, 0, 0, 0 };
            for (int i = 0; i < 4; i++) {
                int xx = s - 1 + i;
                xx = xx < 0 ? 0 : (xx >= n ? n - 1 : xx);
                const float* p = src + ((size_t)y * n + xx) * 4;
                for (int c = 0; c < 4; c++) o[c] += w[i] * p[c];
            }
            memcpy(tmp + ((size_t)y * m + x) * 4, o, 16);
        }
    for (int y = 0; y < m; y++) {                    // down: m rows of m
        float f = y * 0.5f - 0.25f;
        int s = (int)floorf(f);
        float w[4];
        CubicW(f - s, w);
        for (int x = 0; x < m; x++) {
            float o[4] = { 0, 0, 0, 0 };
            for (int i = 0; i < 4; i++) {
                int yy = s - 1 + i;
                yy = yy < 0 ? 0 : (yy >= n ? n - 1 : yy);
                const float* p = tmp + ((size_t)yy * m + x) * 4;
                for (int c = 0; c < 4; c++) o[c] += w[i] * p[c];
            }
            memcpy(dst + ((size_t)y * m + x) * 4, o, 16);
        }
    }
}

// 1-D area weights from n to m (m <= n), as OpenCV's INTER_AREA
struct AreaTap { int from; int count; float w[4]; };
static void AreaTaps(int n, int m, AreaTap* taps) {
    double s = (double)n / m;
    for (int x = 0; x < m; x++) {
        double a = x * s, b = (x + 1) * s;
        int first = (int)floor(a), last = (int)ceil(b) - 1;
        if (last >= n) last = n - 1;
        taps[x].from = first; taps[x].count = 0;
        for (int i = first; i <= last && taps[x].count < 4; i++) {
            double lo = a > i ? a : i, hi = b < i + 1 ? b : i + 1;
            taps[x].w[taps[x].count++] = (float)((hi - lo) / s);
        }
    }
}

// pixels: mip 0 of the original sheet (DXT5 blocks, pw x ph). Motion between neighbouring frames is computed in memory
// by flow_dis.h. Returns a malloc'd DDS file (*size bytes, *levelsOut mips, *levelAtOut offsets past the 128-byte
// header), or nullptr with a reason in why. Every frame (including keyframes) passes through 2x cubic upscaling and
// area downscaling to px so key and interpolated frames match in sharpness and do not pulse across the loop.
// Parallelized across up to 8 worker threads.
static BYTE* MakeSheet(const BYTE* pixels, UINT pw, UINT ph, UINT used, UINT origGrid, UINT cols,
                       UINT rows, UINT times, UINT pxSide, float unit, size_t* size, UINT* levelsOut, size_t* levelAtOut, UINT* wOut, UINT* hOut, char* why) {
    const UINT res = 128;
    if (origGrid == 0 || pw % origGrid != 0 || ph != pw) {
        sprintf_s(why, 160, "the original is %u x %u, not a %u x %u grid", pw, ph, origGrid, origGrid);
        return nullptr;
    }
    const UINT cell = pw / origGrid;
    if (used == 0 || used > origGrid * origGrid || cell == 0 || cell > 1024 || (cell & 3)) {
        sprintf_s(why, 160, "bad sheet dimensions (%u pictures, cell %u)", used, cell);
        return nullptr;
    }
    // the original's pictures, upright (stored: the first picture bottom left, each upside down), premultiplied 0..1
    const size_t cellFloats = (size_t)cell * cell * 4;
    float* frames = (float*)malloc(cellFloats * used * sizeof(float));
    if (!frames) { sprintf_s(why, 160, "no memory"); return nullptr; }
    const UINT bwOrig = pw / 4;
    for (UINT i = 0; i < used; i++) {
        UINT col = i % origGrid, rowStored = origGrid - 1 - i / origGrid;
        float* pic = frames + cellFloats * i;
        for (UINT by = 0; by < cell / 4; by++)
            for (UINT bx = 0; bx < cell / 4; bx++) {
                float px[16][4];
                Dxt::Decode(pixels + ((size_t)(rowStored * cell / 4 + by) * bwOrig + col * cell / 4 + bx) * 16, px);
                for (int k = 0; k < 16; k++) {
                    UINT yStored = by * 4 + k / 4, x = bx * 4 + k % 4, y = cell - 1 - yStored;
                    float* p = pic + ((size_t)y * cell + x) * 4;
                    float a = px[k][3] / 255.0f;
                    p[0] = px[k][0] / 255.0f * a; p[1] = px[k][1] / 255.0f * a; p[2] = px[k][2] / 255.0f * a; p[3] = a;
                }
            }
    }
    const size_t cellPx = (size_t)cell * cell;
    std::vector<uint8_t> grays(cellPx * used);
    for (UINT i = 0; i < used; i++) FlowDis::PremulRgbaToGray(frames + cellFloats * i, (int)cellPx, grays.data() + cellPx * i);
    // the new sheet's levels (DXT5 blocks, zero = transparent black)
    const UINT px = pxSide, W = cols * px, H = rows * px, big = 2 * cell;
    UINT levels = 0;
    while (levels < 16 && ((px >> levels) % 4) == 0 && (px >> levels) >= 4) levels++;
    size_t levelAt[16], total = 0;
    for (UINT l = 0; l < levels; l++) { levelAt[l] = total; total += (size_t)(W >> l) / 4 * ((H >> l) / 4) * 16; }
    BYTE* dds = (BYTE*)calloc(128 + total, 1);
    AreaTap* taps = (AreaTap*)malloc(px * sizeof(AreaTap));
    if (!dds || !taps) { free(dds); free(taps); free(frames); sprintf_s(why, 160, "no memory"); return nullptr; }
    AreaTaps(big, px, taps);
    const UINT count = used * times + 1;
    const float flowScale = (float)res / big, flowUnit = unit * 2.0f;     // (stored in px of the original cell)
    unsigned threads = std::thread::hardware_concurrency();
    threads = threads >= 8 ? threads / 4 : 1;               // (a quarter of the logical processors, at most 4:
    if (threads > 4) threads = 4;                           // the game keeps its own)
    if (threads > used) threads = used;
    volatile bool failed = false;
    auto work = [&](unsigned j) {
#ifdef _WINDOWS_
        if (j) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // (an extra thread: CPU, disk, memory below the game)
#endif
        const size_t bigFloats = (size_t)big * big * 4;
        float* A = (float*)malloc(bigFloats * sizeof(float));
        float* B = (float*)malloc(bigFloats * sizeof(float));
        float* out = (float*)malloc(bigFloats * sizeof(float));
        float* up = (float*)malloc((size_t)big * cell * 4 * sizeof(float));
        float* tmp = (float*)malloc((size_t)px * big * 4 * sizeof(float));
        float* mip = (float*)malloc((size_t)px * px * 4 * sizeof(float));
        FlowDis::Workspace flowWs;
        std::vector<float> flowTmp((size_t)res * res * 2);
        std::vector<signed char> fwBuf((size_t)res * res * 2);
        std::vector<signed char> bwBuf((size_t)res * res * 2);
        if (!A || !B || !out || !up || !tmp || !mip) {
            failed = true;
        } else {
            for (UINT k = j; k < used; k += threads) {
                UINT kn = (k + 1) % used;
                Up2(frames + cellFloats * k, cell, up, A);
                Up2(frames + cellFloats * kn, cell, up, B);
                FlowDis::BuildHudFlowPair(grays.data() + cellPx * k, grays.data() + cellPx * kn,
                                          (int)cell, (int)res, unit, fwBuf.data(), bwBuf.data(), flowTmp.data(), flowWs);
                const signed char* fw = fwBuf.data();
                const signed char* bw = bwBuf.data();
                for (UINT n = 0; n < times + (k == 0 ? 1u : 0u); n++) {
                    UINT i = n < times ? k * times + n : count - 1;      // (k 0 also makes the last: a copy of the first)
                    const float* pic = A;
                    if (n && n < times) {
                        float t = (float)n / times;
                        for (UINT y = 0; y < big; y++) {
                            float fy = (y + 0.5f) * flowScale - 0.5f;
                            int y0 = (int)floorf(fy); float wy = fy - y0;
                            int ya = y0 < 0 ? 0 : (y0 >= (int)res ? res - 1 : y0), yb = y0 + 1 < 0 ? 0 : (y0 + 1 >= (int)res ? res - 1 : y0 + 1);
                            for (UINT x = 0; x < big; x++) {
                                float fx = (x + 0.5f) * flowScale - 0.5f;
                                int x0 = (int)floorf(fx); float wx = fx - x0;
                                int xa = x0 < 0 ? 0 : (x0 >= (int)res ? res - 1 : x0), xb = x0 + 1 < 0 ? 0 : (x0 + 1 >= (int)res ? res - 1 : x0 + 1);
                                float fwd[2], bwd[2];
                                for (int c = 0; c < 2; c++) {
                                    fwd[c] = flowUnit * ((1 - wy) * ((1 - wx) * fw[(ya * res + xa) * 2 + c] + wx * fw[(ya * res + xb) * 2 + c]) +
                                                         wy * ((1 - wx) * fw[(yb * res + xa) * 2 + c] + wx * fw[(yb * res + xb) * 2 + c]));
                                    bwd[c] = flowUnit * ((1 - wy) * ((1 - wx) * bw[(ya * res + xa) * 2 + c] + wx * bw[(ya * res + xb) * 2 + c]) +
                                                         wy * ((1 - wx) * bw[(yb * res + xa) * 2 + c] + wx * bw[(yb * res + xb) * 2 + c]));
                                }
                                float fa[4], fb[4];
                                SampleCubic(A, big, x + t * bwd[0], y + t * bwd[1], fa);
                                SampleCubic(B, big, x + (1 - t) * fwd[0], y + (1 - t) * fwd[1], fb);
                                float* o = out + ((size_t)y * big + x) * 4;
                                for (int c = 0; c < 4; c++) o[c] = (1 - t) * fa[c] + t * fb[c];
                            }
                        }
                        pic = out;
                    }
                    // scaled to px by area: columns, then rows; clipped to 0..1
                    for (UINT y = 0; y < big; y++)
                        for (UINT x = 0; x < px; x++) {
                            float o[4] = { 0, 0, 0, 0 };
                            for (int q = 0; q < taps[x].count; q++) {
                                const float* p = pic + ((size_t)y * big + taps[x].from + q) * 4;
                                for (int c = 0; c < 4; c++) o[c] += taps[x].w[q] * p[c];
                            }
                            memcpy(tmp + ((size_t)y * px + x) * 4, o, 16);
                        }
                    for (UINT y = 0; y < px; y++)
                        for (UINT x = 0; x < px; x++) {
                            float o[4] = { 0, 0, 0, 0 };
                            for (int q = 0; q < taps[y].count; q++) {
                                const float* p = tmp + ((size_t)(taps[y].from + q) * px + x) * 4;
                                for (int c = 0; c < 4; c++) o[c] += taps[y].w[q] * p[c];
                            }
                            for (int c = 0; c < 4; c++) o[c] = o[c] < 0 ? 0 : (o[c] > 1 ? 1 : o[c]);
                            memcpy(mip + ((size_t)y * px + x) * 4, o, 16);
                        }
                    // each level of the cell: DXT5 into its place (stored: the picture's row counted from the bottom, upside down)
                    UINT col = i % cols, rowStored = rows - 1 - i / cols;
                    UINT side = px;
                    for (UINT l = 0; l < levels; l++) {
                        if (l) {                                     // 2 x 2 means, in place
                            UINT half = side / 2;
                            for (UINT y = 0; y < half; y++)
                                for (UINT x = 0; x < half; x++)
                                    for (int c = 0; c < 4; c++)
                                        mip[((size_t)y * half + x) * 4 + c] = 0.25f * (mip[((size_t)(2 * y) * side + 2 * x) * 4 + c] + mip[((size_t)(2 * y) * side + 2 * x + 1) * 4 + c] +
                                                                                       mip[((size_t)(2 * y + 1) * side + 2 * x) * 4 + c] + mip[((size_t)(2 * y + 1) * side + 2 * x + 1) * 4 + c]);
                            side = half;
                        }
                        UINT bwLevel = (W >> l) / 4;
                        BYTE* blocks = dds + 128 + levelAt[l];
                        for (UINT by = 0; by < side / 4; by++)
                            for (UINT bx = 0; bx < side / 4; bx++) {
                                float block[16][4];
                                bool any = false;
                                for (int q = 0; q < 16; q++) {
                                    UINT yStored = by * 4 + q / 4, x = bx * 4 + q % 4, y = side - 1 - yStored;
                                    const float* p = mip + ((size_t)y * side + x) * 4;
                                    float a = p[3];
                                    block[q][3] = a * 255.0f;
                                    for (int c = 0; c < 3; c++) block[q][c] = a > 1e-4f ? (p[c] / a) * 255.0f : 0.0f;
                                    for (int c = 0; c < 4; c++) block[q][c] = block[q][c] < 0 ? 0 : (block[q][c] > 255 ? 255 : block[q][c]);
                                    any = any || block[q][3] >= 0.5f;
                                }
                                if (!any) continue;                  // (left zero: transparent)
                                Dxt::Encode(block, blocks + ((size_t)(rowStored * (side / 4) + by) * bwLevel + col * (side / 4) + bx) * 16);
                            }
                    }
                }
            }
        }
        free(A); free(B); free(out); free(up); free(tmp); free(mip);
    };
    std::vector<std::thread> pool;
    for (unsigned j = 1; j < threads; j++) pool.emplace_back(work, j);
    work(0);
    for (auto& th : pool) th.join();
    free(taps); free(frames);
    if (failed) { free(dds); sprintf_s(why, 160, "no memory"); return nullptr; }
    // write standard 128-byte DXT5 DDS header
    UINT32* h = (UINT32*)dds;
    memcpy(dds, "DDS ", 4);
    h[1] = 124; h[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000; h[3] = H; h[4] = W; h[5] = (W / 4) * (H / 4) * 16; h[6] = 0; h[7] = levels;
    h[19] = 32; h[20] = 0x4; memcpy(dds + 84, "DXT5", 4);
    h[27] = 0x1000 | 0x8 | 0x400000;
    *size = 128 + total;
    *levelsOut = levels;
    for (UINT l = 0; l < levels; l++) levelAtOut[l] = levelAt[l];
    *wOut = W;
    *hOut = H;
    return dds;
}
}  // namespace SheetMake
