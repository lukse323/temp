// Dense Inverse Search (DIS) optical flow and motion-table helpers for HUD and caustic sheets.
// Configured to match OpenCV DIS MEDIUM parameters:
// patch size 8, stride 3, finest scale 1, 25 gradient descent iterations,
// spatial propagation, mean normalization, and variational refinement.
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define FLOW_DIS_SSE2 1
#else
#define FLOW_DIS_SSE2 0
#endif

namespace FlowDis {

struct Params {
    int patchSize = 8;
    int patchStride = 3;
    int finestScale = 1;
    int gradDescentIter = 25;
    int varIter = 5;
    int sorIter = 5;
    float omega = 1.6f;
    float alpha = 20.0f;
    float delta = 5.0f;
    float gamma = 10.0f;
    float epsilon = 0.01f;
    bool useMeanNorm = true;
    bool useSpatialProp = true;
};

static const int kBorder = 16;

struct Workspace {
    static const int kMaxLevels = 8;
    int allocW = 0, allocH = 0, coarsest = 0;
    std::vector<uint8_t> pyr0[kMaxLevels], pyr1[kMaxLevels];
    std::vector<uint8_t> ext0[kMaxLevels], ext1[kMaxLevels];
    std::vector<int16_t> ix[kMaxLevels], iy[kMaxLevels];

    // Per-scale working buffers (sized for finest active scale)
    std::vector<float> sx, sy;       // patch grid flow
    std::vector<float> stSx, stSy;   // patch structure tensor: sum(Ix), sum(Iy)
    std::vector<float> stH11, stH12, stH22; // inverse Hessian of patch
    std::vector<float> ux, uy;       // dense flow at current scale
    std::vector<float> prevUx, prevUy;
    std::vector<float> numX, numY, den;

    // Variational refinement buffers
    std::vector<float> vI0, vI1, vI1w;
    std::vector<float> vIx, vIy, vIz, vIxx, vIxy, vIyy, vIxz, vIyz;
    std::vector<float> vInvNB, vInvNGx, vInvNGy;
    std::vector<float> vTmp0, vTmp1;
    std::vector<float> vDu, vDv, vPsiS;
    std::vector<float> vA11, vA12, vA22, vB1, vB2;
    std::vector<float> vWL, vWR, vWU, vWD;

    void Prepare(int w, int h, const Params& p) {
        int maxScale = 0;
        while ((w >> (maxScale + 1)) >= p.patchSize && (h >> (maxScale + 1)) >= p.patchSize && maxScale + 1 < kMaxLevels)
            maxScale++;
        // Match OpenCV DIS autoSelectCoarsestScale: floor(log2(2 * min(w,h) / (patchSize))) - 2,
        // giving coarsest = 4 (16x16) for 256x256 with patchSize = 8.
        int minDim = w < h ? w : h;
        int c = (int)floor(log((double)minDim / (double)p.patchSize) / log(2.0)) - 1;
        if (c > maxScale) c = maxScale;
        if (c < p.finestScale) c = p.finestScale;
        if (allocW == w && allocH == h && coarsest == c) return;
        allocW = w;
        allocH = h;
        coarsest = c;
        for (int s = 0; s <= coarsest; s++) {
            int ws = w >> s, hs = h >> s;
            int we = ws + 2 * kBorder, he = hs + 2 * kBorder;
            pyr0[s].resize((size_t)ws * hs);
            pyr1[s].resize((size_t)ws * hs);
            ext0[s].resize((size_t)we * he);
            ext1[s].resize((size_t)we * he);
            ix[s].resize((size_t)we * he);
            iy[s].resize((size_t)we * he);
        }
        int wf = w >> p.finestScale, hf = h >> p.finestScale;
        size_t nf = (size_t)wf * hf;
        int wg = (wf - p.patchSize + p.patchStride - 1) / p.patchStride + 1;
        int hg = (hf - p.patchSize + p.patchStride - 1) / p.patchStride + 1;
        size_t ng = (size_t)wg * hg;
        sx.resize(ng); sy.resize(ng);
        stSx.resize(ng); stSy.resize(ng);
        stH11.resize(ng); stH12.resize(ng); stH22.resize(ng);
        ux.resize(nf); uy.resize(nf);
        prevUx.resize(nf); prevUy.resize(nf);
        numX.resize(nf); numY.resize(nf); den.resize(nf);
        vI0.resize(nf); vI1.resize(nf); vI1w.resize(nf);
        vIx.resize(nf); vIy.resize(nf); vIz.resize(nf);
        vIxx.resize(nf); vIxy.resize(nf); vIyy.resize(nf);
        vIxz.resize(nf); vIyz.resize(nf);
        vInvNB.resize(nf); vInvNGx.resize(nf); vInvNGy.resize(nf);
        vTmp0.resize(nf); vTmp1.resize(nf);
        vDu.resize(nf); vDv.resize(nf); vPsiS.resize(nf);
        vA11.resize(nf); vA12.resize(nf); vA22.resize(nf);
        vB1.resize(nf); vB2.resize(nf);
        vWL.resize(nf); vWR.resize(nf); vWU.resize(nf); vWD.resize(nf);
    }
};

static inline int ClampI(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int FastFloor(float x) { int i = (int)x; return i - (x < (float)i); }

struct CubicLut {
    float w[257][4];
    CubicLut() {
        const float A = -0.75f;
        for (int i = 0; i <= 256; i++) {
            float t = i * (1.0f / 256.0f);
            float x0 = 1.0f + t, x1 = t, x2 = 1.0f - t;
            w[i][0] = ((A * x0 - 5.0f * A) * x0 + 8.0f * A) * x0 - 4.0f * A;
            w[i][1] = ((A + 2.0f) * x1 - (A + 3.0f)) * x1 * x1 + 1.0f;
            w[i][2] = ((A + 2.0f) * x2 - (A + 3.0f)) * x2 * x2 + 1.0f;
            w[i][3] = 1.0f - w[i][0] - w[i][1] - w[i][2];
        }
    }
};
static inline const CubicLut& GetCubicLut() { static const CubicLut lut; return lut; }

// 2x2 area downsample of uint8 image (matches cv::resize INTER_AREA for even dimensions)
static void Downsample2x(const uint8_t* src, int sw, int sh, uint8_t* dst) {
    int dw = sw >> 1, dh = sh >> 1;
    for (int y = 0; y < dh; y++) {
        const uint8_t* r0 = src + (size_t)(2 * y) * sw;
        const uint8_t* r1 = r0 + sw;
        uint8_t* o = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            int s = r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1];
            o[x] = (uint8_t)((s + 2) >> 2);
        }
    }
}

// Replicate border of kBorder pixels on all sides
static void MakeBorderReplicate(const uint8_t* src, int w, int h, uint8_t* dst) {
    int we = w + 2 * kBorder;
    for (int y = 0; y < h; y++) {
        uint8_t* row = dst + (size_t)(y + kBorder) * we;
        const uint8_t* srow = src + (size_t)y * w;
        memset(row, srow[0], kBorder);
        memcpy(row + kBorder, srow, w);
        memset(row + kBorder + w, srow[w - 1], kBorder);
    }
    const uint8_t* top = dst + (size_t)kBorder * we;
    const uint8_t* bot = dst + (size_t)(h - 1 + kBorder) * we;
    for (int y = 0; y < kBorder; y++) {
        memcpy(dst + (size_t)y * we, top, we);
        memcpy(dst + (size_t)(h + kBorder + y) * we, bot, we);
    }
}

// 3x3 Sobel spatial gradient on border-padded image (matches cv::spatialGradient, scale 8)
static void SpatialGradient(const uint8_t* ext, int w, int h, int16_t* dx, int16_t* dy) {
    int we = w + 2 * kBorder;
    int he = h + 2 * kBorder;
    memset(dx, 0, (size_t)we * he * sizeof(int16_t));
    memset(dy, 0, (size_t)we * he * sizeof(int16_t));
    for (int y = 1; y < he - 1; y++) {
        const uint8_t* rp = ext + (size_t)(y - 1) * we;
        const uint8_t* rc = ext + (size_t)y * we;
        const uint8_t* rn = ext + (size_t)(y + 1) * we;
        int16_t* ox = dx + (size_t)y * we;
        int16_t* oy = dy + (size_t)y * we;
        for (int x = 1; x < we - 1; x++) {
            int tl = rp[x - 1], tc = rp[x], tr = rp[x + 1];
            int ml = rc[x - 1],             mr = rc[x + 1];
            int bl = rn[x - 1], bc = rn[x], br = rn[x + 1];
            ox[x] = (int16_t)((tr + 2 * mr + br) - (tl + 2 * ml + bl));
            oy[x] = (int16_t)((bl + 2 * bc + br) - (tl + 2 * tc + tr));
        }
    }
}

static void PrecomputeStructureTensor(const int16_t* ixBase, const int16_t* iyBase, int we,
                                      int wGrid, int hGrid, int ps, int stride, bool useMeanNorm,
                                      float* stSx, float* stSy, float* stH11, float* stH12, float* stH22) {
    const float invN = 1.0f / (float)(ps * ps);
    for (int gy = 0; gy < hGrid; gy++) {
        int y0 = gy * stride;
        for (int gx = 0; gx < wGrid; gx++) {
            int x0 = gx * stride;
            double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0, syy = 0.0;
            for (int r = 0; r < ps; r++) {
                const int16_t* px = ixBase + (size_t)(y0 + r) * we + x0;
                const int16_t* py = iyBase + (size_t)(y0 + r) * we + x0;
                for (int c = 0; c < ps; c++) {
                    float gx_v = (float)px[c];
                    float gy_v = (float)py[c];
                    sx += gx_v; sy += gy_v;
                    sxx += gx_v * gx_v; sxy += gx_v * gy_v; syy += gy_v * gy_v;
                }
            }
            float h11 = (float)sxx, h12 = (float)sxy, h22 = (float)syy;
            if (useMeanNorm) {
                h11 -= (float)(sx * sx) * invN;
                h12 -= (float)(sx * sy) * invN;
                h22 -= (float)(sy * sy) * invN;
            }
            float det = h11 * h22 - h12 * h12;
            if (det < 1e-6f) {
                h11 += 1.0f;
                h22 += 1.0f;
                det = h11 * h22 - h12 * h12;
            }
            float invDet = 1.0f / det;
            int idx = gy * wGrid + gx;
            stSx[idx] = (float)sx;
            stSy[idx] = (float)sy;
            stH11[idx] = h22 * invDet;
            stH12[idx] = -h12 * invDet;
            stH22[idx] = h11 * invDet;
        }
    }
}

// Compute patch SSD (with optional zero-mean normalization) for 8x8 patch at (x0, y0) with flow (ux, uy)
static inline float ComputePatchSSD8(const uint8_t* i0Base, const uint8_t* i1Base, int we, int w, int h,
                                     int x0, int y0, float ux, float uy, bool useMeanNorm) {
    float fx = x0 + ux;
    float fy = y0 + uy;
    int ix = FastFloor(fx);
    int iy = FastFloor(fy);
    float wx = fx - ix;
    float wy = fy - iy;
    int maxX = w + kBorder - 9;
    int maxY = h + kBorder - 9;
    if (ix < -kBorder) { ix = -kBorder; wx = 0.0f; }
    else if (ix > maxX) { ix = maxX; wx = 0.0f; }
    if (iy < -kBorder) { iy = -kBorder; wy = 0.0f; }
    else if (iy > maxY) { iy = maxY; wy = 0.0f; }

    float w00 = (1.0f - wx) * (1.0f - wy);
    float w01 = wx * (1.0f - wy);
    float w10 = (1.0f - wx) * wy;
    float w11 = wx * wy;

#if FLOW_DIS_SSE2
    __m128 vw00 = _mm_set1_ps(w00), vw01 = _mm_set1_ps(w01);
    __m128 vw10 = _mm_set1_ps(w10), vw11 = _mm_set1_ps(w11);
    __m128 vSum = _mm_setzero_ps(), vSq = _mm_setzero_ps();
    __m128i zero = _mm_setzero_si128();
    for (int r = 0; r < 8; r++) {
        const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
        const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
        const uint8_t* p1b = p1a + we;
        __m128i b0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p0), zero);
        __m128i a0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1a), zero);
        __m128i a1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1a + 1)), zero);
        __m128i c0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1b), zero);
        __m128i c1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1b + 1)), zero);

        // First 4 pixels
        __m128 f0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(b0, zero));
        __m128 f1 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a0, zero))),
                       _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a1, zero)))),
            _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c0, zero))),
                       _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c1, zero)))));
        __m128 d0 = _mm_sub_ps(f1, f0);
        vSum = _mm_add_ps(vSum, d0);
        vSq = _mm_add_ps(vSq, _mm_mul_ps(d0, d0));

        // Second 4 pixels
        __m128 g0 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(b0, zero));
        __m128 g1 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a0, zero))),
                       _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a1, zero)))),
            _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c0, zero))),
                       _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c1, zero)))));
        __m128 d1 = _mm_sub_ps(g1, g0);
        vSum = _mm_add_ps(vSum, d1);
        vSq = _mm_add_ps(vSq, _mm_mul_ps(d1, d1));
    }
    alignas(16) float tmpS[4], tmpQ[4];
    _mm_store_ps(tmpS, vSum);
    _mm_store_ps(tmpQ, vSq);
    float sumDiff = tmpS[0] + tmpS[1] + tmpS[2] + tmpS[3];
    float sumSq = tmpQ[0] + tmpQ[1] + tmpQ[2] + tmpQ[3];
#else
    float sumDiff = 0.0f, sumSq = 0.0f;
    for (int r = 0; r < 8; r++) {
        const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
        const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
        const uint8_t* p1b = p1a + we;
        for (int c = 0; c < 8; c++) {
            float v1 = w00 * p1a[c] + w01 * p1a[c + 1] + w10 * p1b[c] + w11 * p1b[c + 1];
            float d = v1 - (float)p0[c];
            sumDiff += d;
            sumSq += d * d;
        }
    }
#endif
    return useMeanNorm ? (sumSq - sumDiff * sumDiff * (1.0f / 64.0f)) : sumSq;
}

// One inverse-compositional Gauss-Newton step on an 8x8 patch; returns patch SSD and outputs (dUx, dUy)
static inline float ProcessPatch8(const uint8_t* i0Base, const uint8_t* i1Base,
                                  const int16_t* ixBase, const int16_t* iyBase,
                                  int we, int w, int h, int x0, int y0,
                                  float ux, float uy, float sx, float sy,
                                  float invH11, float invH12, float invH22,
                                  bool useMeanNorm, float& dux, float& duy) {
    float fx = x0 + ux;
    float fy = y0 + uy;
    int ix = FastFloor(fx);
    int iy = FastFloor(fy);
    float wx = fx - ix;
    float wy = fy - iy;
    int maxX = w + kBorder - 9;
    int maxY = h + kBorder - 9;
    if (ix < -kBorder) { ix = -kBorder; wx = 0.0f; }
    else if (ix > maxX) { ix = maxX; wx = 0.0f; }
    if (iy < -kBorder) { iy = -kBorder; wy = 0.0f; }
    else if (iy > maxY) { iy = maxY; wy = 0.0f; }

    float w00 = (1.0f - wx) * (1.0f - wy);
    float w01 = wx * (1.0f - wy);
    float w10 = (1.0f - wx) * wy;
    float w11 = wx * wy;

#if FLOW_DIS_SSE2
    __m128 vw00 = _mm_set1_ps(w00), vw01 = _mm_set1_ps(w01);
    __m128 vw10 = _mm_set1_ps(w10), vw11 = _mm_set1_ps(w11);
    __m128 vSum = _mm_setzero_ps(), vSq = _mm_setzero_ps();
    __m128 vBx = _mm_setzero_ps(), vBy = _mm_setzero_ps();
    __m128i zero = _mm_setzero_si128();
    for (int r = 0; r < 8; r++) {
        const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
        const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
        const uint8_t* p1b = p1a + we;
        const int16_t* gx = ixBase + (size_t)(y0 + r) * we + x0;
        const int16_t* gy = iyBase + (size_t)(y0 + r) * we + x0;

        __m128i b0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p0), zero);
        __m128i a0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1a), zero);
        __m128i a1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1a + 1)), zero);
        __m128i c0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1b), zero);
        __m128i c1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1b + 1)), zero);
        __m128i ix16 = _mm_loadu_si128((const __m128i*)gx);
        __m128i iy16 = _mm_loadu_si128((const __m128i*)gy);
        __m128i ixSign = _mm_cmpgt_epi16(zero, ix16);
        __m128i iySign = _mm_cmpgt_epi16(zero, iy16);

        // Low 4 pixels
        __m128 f0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(b0, zero));
        __m128 f1 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a0, zero))),
                       _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a1, zero)))),
            _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c0, zero))),
                       _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c1, zero)))));
        __m128 d0 = _mm_sub_ps(f1, f0);
        __m128 gx0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(ix16, ixSign));
        __m128 gy0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(iy16, iySign));
        vSum = _mm_add_ps(vSum, d0);
        vSq = _mm_add_ps(vSq, _mm_mul_ps(d0, d0));
        vBx = _mm_add_ps(vBx, _mm_mul_ps(d0, gx0));
        vBy = _mm_add_ps(vBy, _mm_mul_ps(d0, gy0));

        // High 4 pixels
        __m128 g0 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(b0, zero));
        __m128 g1 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a0, zero))),
                       _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a1, zero)))),
            _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c0, zero))),
                       _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c1, zero)))));
        __m128 d1 = _mm_sub_ps(g1, g0);
        __m128 gx1 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(ix16, ixSign));
        __m128 gy1 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(iy16, iySign));
        vSum = _mm_add_ps(vSum, d1);
        vSq = _mm_add_ps(vSq, _mm_mul_ps(d1, d1));
        vBx = _mm_add_ps(vBx, _mm_mul_ps(d1, gx1));
        vBy = _mm_add_ps(vBy, _mm_mul_ps(d1, gy1));
    }
    alignas(16) float tmpS[4], tmpQ[4], tmpX[4], tmpY[4];
    _mm_store_ps(tmpS, vSum);
    _mm_store_ps(tmpQ, vSq);
    _mm_store_ps(tmpX, vBx);
    _mm_store_ps(tmpY, vBy);
    float sumDiff = tmpS[0] + tmpS[1] + tmpS[2] + tmpS[3];
    float sumSq = tmpQ[0] + tmpQ[1] + tmpQ[2] + tmpQ[3];
    float bx = tmpX[0] + tmpX[1] + tmpX[2] + tmpX[3];
    float by = tmpY[0] + tmpY[1] + tmpY[2] + tmpY[3];
#else
    float sumDiff = 0.0f, sumSq = 0.0f, bx = 0.0f, by = 0.0f;
    for (int r = 0; r < 8; r++) {
        const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
        const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
        const uint8_t* p1b = p1a + we;
        const int16_t* gx = ixBase + (size_t)(y0 + r) * we + x0;
        const int16_t* gy = iyBase + (size_t)(y0 + r) * we + x0;
        for (int c = 0; c < 8; c++) {
            float v1 = w00 * p1a[c] + w01 * p1a[c + 1] + w10 * p1b[c] + w11 * p1b[c + 1];
            float d = v1 - (float)p0[c];
            sumDiff += d;
            sumSq += d * d;
            bx += d * (float)gx[c];
            by += d * (float)gy[c];
        }
    }
#endif
    if (useMeanNorm) {
        float meanDiff = sumDiff * (1.0f / 64.0f);
        bx -= sx * meanDiff;
        by -= sy * meanDiff;
        sumSq -= sumDiff * meanDiff;
    }
    dux = -(invH11 * bx + invH12 * by);
    duy = -(invH12 * bx + invH22 * by);
    return sumSq;
}

static void PatchInverseSearch(const uint8_t* i0Base, const uint8_t* i1Base,
                               const int16_t* ixBase, const int16_t* iyBase,
                               int w, int h, int wGrid, int hGrid,
                               const Params& p, Workspace& ws) {
    int we = w + 2 * kBorder;
    int ps = p.patchSize, stride = p.patchStride;
    float maxDeltaSq = (float)(ps * ps);
    int passes = p.useSpatialProp ? 2 : 1;

    // Initialize patch flow from current dense flow estimate (ux, uy)
    for (int gy = 0; gy < hGrid; gy++) {
        int yc = ClampI(gy * stride + ps / 2, 0, h - 1);
        for (int gx = 0; gx < wGrid; gx++) {
            int xc = ClampI(gx * stride + ps / 2, 0, w - 1);
            int idx = gy * wGrid + gx;
            ws.sx[idx] = ws.ux[yc * w + xc];
            ws.sy[idx] = ws.uy[yc * w + xc];
        }
    }

    for (int pass = 0; pass < passes; pass++) {
        int yStart = (pass == 0) ? 0 : (hGrid - 1);
        int yEnd   = (pass == 0) ? hGrid : -1;
        int yStep  = (pass == 0) ? 1 : -1;
        int xStart = (pass == 0) ? 0 : (wGrid - 1);
        int xEnd   = (pass == 0) ? wGrid : -1;
        int xStep  = (pass == 0) ? 1 : -1;

        for (int gy = yStart; gy != yEnd; gy += yStep) {
            int y0 = gy * stride;
            for (int gx = xStart; gx != xEnd; gx += xStep) {
                int x0 = gx * stride;
                int idx = gy * wGrid + gx;
                float curUx = ws.sx[idx];
                float curUy = ws.sy[idx];

                if (p.useSpatialProp) {
                    float minSSD = ComputePatchSSD8(i0Base, i1Base, we, w, h, x0, y0, curUx, curUy, p.useMeanNorm);
                    int nx = gx - xStep;
                    if (nx >= 0 && nx < wGrid) {
                        int nIdx = gy * wGrid + nx;
                        float ssd = ComputePatchSSD8(i0Base, i1Base, we, w, h, x0, y0, ws.sx[nIdx], ws.sy[nIdx], p.useMeanNorm);
                        if (ssd < minSSD) { minSSD = ssd; curUx = ws.sx[nIdx]; curUy = ws.sy[nIdx]; }
                    }
                    int ny = gy - yStep;
                    if (ny >= 0 && ny < hGrid) {
                        int nIdx = ny * wGrid + gx;
                        float ssd = ComputePatchSSD8(i0Base, i1Base, we, w, h, x0, y0, ws.sx[nIdx], ws.sy[nIdx], p.useMeanNorm);
                        if (ssd < minSSD) { minSSD = ssd; curUx = ws.sx[nIdx]; curUy = ws.sy[nIdx]; }
                    }
                }

                float initUx = curUx, initUy = curUy;
                float prevSSD = 1e30f;
                float prevDux = 0.0f, prevDuy = 0.0f;
                float stSx = ws.stSx[idx], stSy = ws.stSy[idx];
                float invH11 = ws.stH11[idx], invH12 = ws.stH12[idx], invH22 = ws.stH22[idx];

                for (int it = 0; it < p.gradDescentIter; it++) {
                    float dux = 0.0f, duy = 0.0f;
                    float ssd = ProcessPatch8(i0Base, i1Base, ixBase, iyBase, we, w, h, x0, y0,
                                              curUx, curUy, stSx, stSy, invH11, invH12, invH22,
                                              p.useMeanNorm, dux, duy);
                    if (it > 0 && ssd >= prevSSD) {
                        curUx -= prevDux;
                        curUy -= prevDuy;
                        break;
                    }
                    prevSSD = ssd;
                    prevDux = dux;
                    prevDuy = duy;
                    curUx += dux;
                    curUy += duy;
                    if (dux * dux + duy * duy < 1e-4f) break;
                }

                float dxTot = curUx - initUx;
                float dyTot = curUy - initUy;
                if (dxTot * dxTot + dyTot * dyTot > maxDeltaSq) {
                    curUx = initUx;
                    curUy = initUy;
                }
                ws.sx[idx] = curUx;
                ws.sy[idx] = curUy;
            }
        }
    }
}

static void Densification(const uint8_t* i0Base, const uint8_t* i1Base, int w, int h,
                          int wGrid, int hGrid, const Params& p, Workspace& ws) {
    int we = w + 2 * kBorder;
    int ps = p.patchSize, stride = p.patchStride;
    size_t n = (size_t)w * h;
    memset(ws.numX.data(), 0, n * sizeof(float));
    memset(ws.numY.data(), 0, n * sizeof(float));
    memset(ws.den.data(), 0, n * sizeof(float));

    int maxX = w + kBorder - ps - 1;
    int maxY = h + kBorder - ps - 1;

    float* numX = ws.numX.data();
    float* numY = ws.numY.data();
    float* den = ws.den.data();

#if FLOW_DIS_SSE2
    __m128i zero = _mm_setzero_si128();
    __m128 vOne = _mm_set1_ps(1.0f);
    __m128 vSignMask = _mm_set1_ps(-0.0f);
#endif

    for (int gy = 0; gy < hGrid; gy++) {
        int y0 = gy * stride;
        int rEnd = (y0 + ps <= h) ? ps : (h - y0);
        for (int gx = 0; gx < wGrid; gx++) {
            int x0 = gx * stride;
            int cEnd = (x0 + ps <= w) ? ps : (w - x0);
            int idx = gy * wGrid + gx;
            float ux = ws.sx[idx];
            float uy = ws.sy[idx];

            float fx = x0 + ux, fy = y0 + uy;
            int ix = FastFloor(fx), iy = FastFloor(fy);
            float wx = fx - ix, wy = fy - iy;
            if (ix < -kBorder) { ix = -kBorder; wx = 0.0f; }
            else if (ix > maxX) { ix = maxX; wx = 0.0f; }
            if (iy < -kBorder) { iy = -kBorder; wy = 0.0f; }
            else if (iy > maxY) { iy = maxY; wy = 0.0f; }

            float w00 = (1.0f - wx) * (1.0f - wy);
            float w01 = wx * (1.0f - wy);
            float w10 = (1.0f - wx) * wy;
            float w11 = wx * wy;

#if FLOW_DIS_SSE2
            if (cEnd == 8) {
                __m128 vw00 = _mm_set1_ps(w00), vw01 = _mm_set1_ps(w01);
                __m128 vw10 = _mm_set1_ps(w10), vw11 = _mm_set1_ps(w11);
                __m128 vUx = _mm_set1_ps(ux), vUy = _mm_set1_ps(uy);
                for (int r = 0; r < rEnd; r++) {
                    const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
                    const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
                    const uint8_t* p1b = p1a + we;
                    int rowOff = (y0 + r) * w + x0;

                    __m128i b0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p0), zero);
                    __m128i a0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1a), zero);
                    __m128i a1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1a + 1)), zero);
                    __m128i c0 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)p1b), zero);
                    __m128i c1 = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p1b + 1)), zero);

                    // Low 4 pixels
                    __m128 f0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(b0, zero));
                    __m128 f1 = _mm_add_ps(
                        _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a0, zero))),
                                   _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpacklo_epi16(a1, zero)))),
                        _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c0, zero))),
                                   _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpacklo_epi16(c1, zero)))));
                    __m128 ad0 = _mm_andnot_ps(vSignMask, _mm_sub_ps(f1, f0));
                    __m128 wt0 = _mm_div_ps(vOne, _mm_max_ps(vOne, ad0));
                    _mm_storeu_ps(numX + rowOff, _mm_add_ps(_mm_loadu_ps(numX + rowOff), _mm_mul_ps(wt0, vUx)));
                    _mm_storeu_ps(numY + rowOff, _mm_add_ps(_mm_loadu_ps(numY + rowOff), _mm_mul_ps(wt0, vUy)));
                    _mm_storeu_ps(den + rowOff,  _mm_add_ps(_mm_loadu_ps(den + rowOff), wt0));

                    // High 4 pixels
                    __m128 g0 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(b0, zero));
                    __m128 g1 = _mm_add_ps(
                        _mm_add_ps(_mm_mul_ps(vw00, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a0, zero))),
                                   _mm_mul_ps(vw01, _mm_cvtepi32_ps(_mm_unpackhi_epi16(a1, zero)))),
                        _mm_add_ps(_mm_mul_ps(vw10, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c0, zero))),
                                   _mm_mul_ps(vw11, _mm_cvtepi32_ps(_mm_unpackhi_epi16(c1, zero)))));
                    __m128 ad1 = _mm_andnot_ps(vSignMask, _mm_sub_ps(g1, g0));
                    __m128 wt1 = _mm_div_ps(vOne, _mm_max_ps(vOne, ad1));
                    _mm_storeu_ps(numX + rowOff + 4, _mm_add_ps(_mm_loadu_ps(numX + rowOff + 4), _mm_mul_ps(wt1, vUx)));
                    _mm_storeu_ps(numY + rowOff + 4, _mm_add_ps(_mm_loadu_ps(numY + rowOff + 4), _mm_mul_ps(wt1, vUy)));
                    _mm_storeu_ps(den + rowOff + 4,  _mm_add_ps(_mm_loadu_ps(den + rowOff + 4), wt1));
                }
                continue;
            }
#endif
            for (int r = 0; r < rEnd; r++) {
                const uint8_t* p0 = i0Base + (size_t)(y0 + r) * we + x0;
                const uint8_t* p1a = i1Base + (size_t)(iy + r) * we + ix;
                const uint8_t* p1b = p1a + we;
                int rowOff = (y0 + r) * w + x0;
                for (int c = 0; c < cEnd; c++) {
                    float v1 = w00 * p1a[c] + w01 * p1a[c + 1] + w10 * p1b[c] + w11 * p1b[c + 1];
                    float diff = fabsf(v1 - (float)p0[c]);
                    float wt = 1.0f / (diff > 1.0f ? diff : 1.0f);
                    numX[rowOff + c] += wt * ux;
                    numY[rowOff + c] += wt * uy;
                    den[rowOff + c] += wt;
                }
            }
        }
    }

    for (size_t i = 0; i < n; i++) {
        float d = den[i];
        if (d > 0.0f) {
            float invD = 1.0f / d;
            ws.ux[i] = numX[i] * invD;
            ws.uy[i] = numY[i] * invD;
        }
    }
}

// 5-tap derivative [-1, 8, 0, -8, 1] / 12 with BORDER_REPLICATE (matches OpenCV VariationalRefinement)
static void DerivX5(const float* src, int w, int h, float* dst) {
    const float k1 = 1.0f / 12.0f, k2 = 8.0f / 12.0f;
    for (int y = 0; y < h; y++) {
        const float* r = src + (size_t)y * w;
        float* o = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            float xm2 = r[ClampI(x - 2, 0, w - 1)];
            float xm1 = r[ClampI(x - 1, 0, w - 1)];
            float xp1 = r[ClampI(x + 1, 0, w - 1)];
            float xp2 = r[ClampI(x + 2, 0, w - 1)];
            o[x] = k1 * (xm2 - xp2) + k2 * (xp1 - xm1);
        }
    }
}

static void DerivY5(const float* src, int w, int h, float* dst) {
    const float k1 = 1.0f / 12.0f, k2 = 8.0f / 12.0f;
    for (int y = 0; y < h; y++) {
        const float* rm2 = src + (size_t)ClampI(y - 2, 0, h - 1) * w;
        const float* rm1 = src + (size_t)ClampI(y - 1, 0, h - 1) * w;
        const float* rp1 = src + (size_t)ClampI(y + 1, 0, h - 1) * w;
        const float* rp2 = src + (size_t)ClampI(y + 2, 0, h - 1) * w;
        float* o = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            o[x] = k1 * (rm2[x] - rp2[x]) + k2 * (rp1[x] - rm1[x]);
        }
    }
}

static inline void CubicWeights(float t, float w[4]) {
    const float A = -0.75f;
    float x0 = 1.0f + t, x1 = t, x2 = 1.0f - t;
    w[0] = ((A * x0 - 5.0f * A) * x0 + 8.0f * A) * x0 - 4.0f * A;
    w[1] = ((A + 2.0f) * x1 - (A + 3.0f)) * x1 * x1 + 1.0f;
    w[2] = ((A + 2.0f) * x2 - (A + 3.0f)) * x2 * x2 + 1.0f;
    w[3] = 1.0f - w[0] - w[1] - w[2];
}

// Bicubic warp of single-channel float image with BORDER_REPLICATE (matches OpenCV VariationalRefinement)
static void WarpBicubic(const float* src, int w, int h, const float* u, const float* v, float* dst) {
    const CubicLut& lut = GetCubicLut();
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int idx = y * w + x;
            float sx = (float)x + u[idx];
            float sy = (float)y + v[idx];
            int x0 = FastFloor(sx), y0 = FastFloor(sy);
            const float* wx = lut.w[(int)((sx - x0) * 256.0f + 0.5f)];
            const float* wy = lut.w[(int)((sy - y0) * 256.0f + 0.5f)];
            if (x0 >= 1 && x0 + 2 < w && y0 >= 1 && y0 + 2 < h) {
                const float* row = src + (size_t)(y0 - 1) * w + (x0 - 1);
#if FLOW_DIS_SSE2
                __m128 acc = _mm_mul_ps(_mm_set1_ps(wy[0]), _mm_loadu_ps(row));
                acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[1]), _mm_loadu_ps(row + w)));
                acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[2]), _mm_loadu_ps(row + 2 * w)));
                acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[3]), _mm_loadu_ps(row + 3 * w)));
                __m128 prod = _mm_mul_ps(acc, _mm_loadu_ps(wx));
                __m128 shuf = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(2, 3, 0, 1));
                __m128 sums = _mm_add_ps(prod, shuf);
                shuf = _mm_movehl_ps(shuf, sums);
                dst[idx] = _mm_cvtss_f32(_mm_add_ss(sums, shuf));
#else
                float sum = 0.0f;
                for (int j = 0; j < 4; j++, row += w) {
                    sum += wy[j] * (wx[0] * row[0] + wx[1] * row[1] + wx[2] * row[2] + wx[3] * row[3]);
                }
                dst[idx] = sum;
#endif
            } else {
                int xs[4] = { ClampI(x0 - 1, 0, w - 1), ClampI(x0, 0, w - 1), ClampI(x0 + 1, 0, w - 1), ClampI(x0 + 2, 0, w - 1) };
                float sum = 0.0f;
                for (int j = 0; j < 4; j++) {
                    const float* row = src + (size_t)ClampI(y0 - 1 + j, 0, h - 1) * w;
                    sum += wy[j] * (wx[0] * row[xs[0]] + wx[1] * row[xs[1]] + wx[2] * row[xs[2]] + wx[3] * row[xs[3]]);
                }
                dst[idx] = sum;
            }
        }
    }
}

// Variational refinement with gradient-normalized data terms and red-black SOR
static void VariationalRefine(const uint8_t* i0, const uint8_t* i1, int w, int h,
                              const Params& p, Workspace& ws) {
    size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        ws.vI0[i] = (float)i0[i];
        ws.vI1[i] = (float)i1[i];
    }
    WarpBicubic(ws.vI1.data(), w, h, ws.ux.data(), ws.uy.data(), ws.vI1w.data());

    // Spatial and temporal derivatives
    DerivX5(ws.vI0.data(), w, h, ws.vTmp0.data());
    DerivX5(ws.vI1w.data(), w, h, ws.vTmp1.data());
    for (size_t i = 0; i < n; i++) {
        ws.vIx[i] = 0.5f * (ws.vTmp0[i] + ws.vTmp1[i]);
        ws.vIxz[i] = ws.vTmp1[i] - ws.vTmp0[i];
    }

    DerivY5(ws.vI0.data(), w, h, ws.vTmp0.data());
    DerivY5(ws.vI1w.data(), w, h, ws.vTmp1.data());
    for (size_t i = 0; i < n; i++) {
        ws.vIy[i] = 0.5f * (ws.vTmp0[i] + ws.vTmp1[i]);
        ws.vIyz[i] = ws.vTmp1[i] - ws.vTmp0[i];
        ws.vIz[i] = ws.vI1w[i] - ws.vI0[i];
    }

    DerivX5(ws.vIx.data(), w, h, ws.vIxx.data());
    DerivY5(ws.vIx.data(), w, h, ws.vTmp0.data());
    DerivX5(ws.vIy.data(), w, h, ws.vTmp1.data());
    for (size_t i = 0; i < n; i++) ws.vIxy[i] = 0.5f * (ws.vTmp0[i] + ws.vTmp1[i]);
    DerivY5(ws.vIy.data(), w, h, ws.vIyy.data());

    const float epsSq = p.epsilon * p.epsilon;
    const float zetaSq = 0.01f;
    for (size_t i = 0; i < n; i++) {
        float ix = ws.vIx[i], iy = ws.vIy[i];
        float ixx = ws.vIxx[i], ixy = ws.vIxy[i], iyy = ws.vIyy[i];
        ws.vInvNB[i] = 1.0f / (ix * ix + iy * iy + zetaSq);
        ws.vInvNGx[i] = 1.0f / (ixx * ixx + ixy * ixy + zetaSq);
        ws.vInvNGy[i] = 1.0f / (ixy * ixy + iyy * iyy + zetaSq);
    }

    memset(ws.vDu.data(), 0, n * sizeof(float));
    memset(ws.vDv.data(), 0, n * sizeof(float));

    const float alpha = p.alpha, delta = p.delta, gamma = p.gamma;
    const float omega = p.omega, oneMinusOmega = 1.0f - omega;

    float* U = ws.ux.data();
    float* V = ws.uy.data();
    float* dU = ws.vDu.data();
    float* dV = ws.vDv.data();
    float* wL = ws.vWL.data();
    float* wR = ws.vWR.data();
    float* wU = ws.vWU.data();
    float* wD = ws.vWD.data();
    float* invA11 = ws.vA11.data();
    float* invA22 = ws.vA22.data();
    float* A12 = ws.vA12.data();
    float* B1 = ws.vB1.data();
    float* B2 = ws.vB2.data();

    for (int fp = 0; fp < p.varIter; fp++) {
        // 1. Smoothness weight psi_s from gradient of (U+dU, V+dV)
        for (int y = 0; y < h; y++) {
            int ym = y > 0 ? y - 1 : 0;
            int yp = y + 1 < h ? y + 1 : h - 1;
            int r = y * w, rm = ym * w, rp = yp * w;
            for (int x = 0; x < w; x++) {
                int xm = x > 0 ? x - 1 : 0;
                int xp = x + 1 < w ? x + 1 : w - 1;
                float u_x = 0.5f * ((U[r + xp] + dU[r + xp]) - (U[r + xm] + dU[r + xm]));
                float u_y = 0.5f * ((U[rp + x] + dU[rp + x]) - (U[rm + x] + dU[rm + x]));
                float v_x = 0.5f * ((V[r + xp] + dV[r + xp]) - (V[r + xm] + dV[r + xm]));
                float v_y = 0.5f * ((V[rp + x] + dV[rp + x]) - (V[rm + x] + dV[rm + x]));
                ws.vPsiS[r + x] = alpha / sqrtf(u_x * u_x + u_y * u_y + v_x * v_x + v_y * v_y + epsSq);
            }
        }

        // 2. Edge weights and normalized data + gradient constancy terms
        for (int y = 0; y < h; y++) {
            int r = y * w;
            for (int x = 0; x < w; x++) {
                int i = r + x;
                float ps = ws.vPsiS[i];
                float wl = (x > 0)     ? 0.5f * (ps + ws.vPsiS[i - 1]) : 0.0f;
                float wr = (x + 1 < w) ? 0.5f * (ps + ws.vPsiS[i + 1]) : 0.0f;
                float wu = (y > 0)     ? 0.5f * (ps + ws.vPsiS[i - w]) : 0.0f;
                float wd = (y + 1 < h) ? 0.5f * (ps + ws.vPsiS[i + w]) : 0.0f;
                float wSum = wl + wr + wu + wd;
                wL[i] = wl; wR[i] = wr; wU[i] = wu; wD[i] = wd;

                float sU = (x > 0 ? wl * (U[i - 1] - U[i]) : 0.0f)
                         + (x + 1 < w ? wr * (U[i + 1] - U[i]) : 0.0f)
                         + (y > 0 ? wu * (U[i - w] - U[i]) : 0.0f)
                         + (y + 1 < h ? wd * (U[i + w] - U[i]) : 0.0f);
                float sV = (x > 0 ? wl * (V[i - 1] - V[i]) : 0.0f)
                         + (x + 1 < w ? wr * (V[i + 1] - V[i]) : 0.0f)
                         + (y > 0 ? wu * (V[i - w] - V[i]) : 0.0f)
                         + (y + 1 < h ? wd * (V[i + w] - V[i]) : 0.0f);

                float ix = ws.vIx[i], iy = ws.vIy[i], iz = ws.vIz[i];
                float ixx = ws.vIxx[i], ixy = ws.vIxy[i], iyy = ws.vIyy[i];
                float ixz = ws.vIxz[i], iyz = ws.vIyz[i];
                float du = dU[i], dv = dV[i];

                float invNB = ws.vInvNB[i];
                float rb = iz + ix * du + iy * dv;
                float psiB = (delta / sqrtf(rb * rb * invNB + epsSq)) * invNB;

                float invNGx = ws.vInvNGx[i], invNGy = ws.vInvNGy[i];
                float rgx = ixz + ixx * du + ixy * dv;
                float rgy = iyz + ixy * du + iyy * dv;
                float psiGx = (gamma / sqrtf(rgx * rgx * invNGx + epsSq)) * invNGx;
                float psiGy = (gamma / sqrtf(rgy * rgy * invNGy + epsSq)) * invNGy;

                invA11[i] = omega / (psiB * ix * ix + psiGx * ixx * ixx + psiGy * ixy * ixy + wSum);
                invA22[i] = omega / (psiB * iy * iy + psiGx * ixy * ixy + psiGy * iyy * iyy + wSum);
                A12[i] = psiB * ix * iy + psiGx * ixx * ixy + psiGy * ixy * iyy;
                B1[i] = -(psiB * ix * iz + psiGx * ixx * ixz + psiGy * ixy * iyz) + sU;
                B2[i] = -(psiB * iy * iz + psiGx * ixy * ixz + psiGy * iyy * iyz) + sV;
            }
        }

        // 3. Red-Black SOR (branchless interior, guarded border)
        for (int sor = 0; sor < p.sorIter; sor++) {
            for (int color = 0; color < 2; color++) {
                // Interior rows (1 .. h-2)
                for (int y = 1; y < h - 1; y++) {
                    int rowOff = y * w;
                    int xStart = (y + color) & 1;
                    if (xStart == 0) {
                        int i = rowOff;
                        float sigU = wR[i] * dU[i + 1] + wU[i] * dU[i - w] + wD[i] * dU[i + w];
                        float sigV = wR[i] * dV[i + 1] + wU[i] * dV[i - w] + wD[i] * dV[i + w];
                        float a12 = A12[i];
                        dU[i] = oneMinusOmega * dU[i] + invA11[i] * (B1[i] + sigU - a12 * dV[i]);
                        dV[i] = oneMinusOmega * dV[i] + invA22[i] * (B2[i] + sigV - a12 * dU[i]);
                        xStart = 2;
                    }
                    for (int x = xStart; x < w - 1; x += 2) {
                        int i = rowOff + x;
                        float sigU = wL[i] * dU[i - 1] + wR[i] * dU[i + 1] + wU[i] * dU[i - w] + wD[i] * dU[i + w];
                        float sigV = wL[i] * dV[i - 1] + wR[i] * dV[i + 1] + wU[i] * dV[i - w] + wD[i] * dV[i + w];
                        float a12 = A12[i];
                        dU[i] = oneMinusOmega * dU[i] + invA11[i] * (B1[i] + sigU - a12 * dV[i]);
                        dV[i] = oneMinusOmega * dV[i] + invA22[i] * (B2[i] + sigV - a12 * dU[i]);
                    }
                    if (((w - 1 + y) & 1) == color) {
                        int i = rowOff + w - 1;
                        float sigU = wL[i] * dU[i - 1] + wU[i] * dU[i - w] + wD[i] * dU[i + w];
                        float sigV = wL[i] * dV[i - 1] + wU[i] * dV[i - w] + wD[i] * dV[i + w];
                        float a12 = A12[i];
                        dU[i] = oneMinusOmega * dU[i] + invA11[i] * (B1[i] + sigU - a12 * dV[i]);
                        dV[i] = oneMinusOmega * dV[i] + invA22[i] * (B2[i] + sigV - a12 * dU[i]);
                    }
                }
                // Top and bottom rows
                for (int edge = 0; edge < 2; edge++) {
                    int y = edge ? (h - 1) : 0;
                    int rowOff = y * w;
                    for (int x = (y + color) & 1; x < w; x += 2) {
                        int i = rowOff + x;
                        float sigU = (x > 0 ? wL[i] * dU[i - 1] : 0.0f)
                                   + (x + 1 < w ? wR[i] * dU[i + 1] : 0.0f)
                                   + (y > 0 ? wU[i] * dU[i - w] : 0.0f)
                                   + (y + 1 < h ? wD[i] * dU[i + w] : 0.0f);
                        float sigV = (x > 0 ? wL[i] * dV[i - 1] : 0.0f)
                                   + (x + 1 < w ? wR[i] * dV[i + 1] : 0.0f)
                                   + (y > 0 ? wU[i] * dV[i - w] : 0.0f)
                                   + (y + 1 < h ? wD[i] * dV[i + w] : 0.0f);
                        float a12 = A12[i];
                        dU[i] = oneMinusOmega * dU[i] + invA11[i] * (B1[i] + sigU - a12 * dV[i]);
                        dV[i] = oneMinusOmega * dV[i] + invA22[i] * (B2[i] + sigV - a12 * dU[i]);
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < n; i++) {
        U[i] += dU[i];
        V[i] += dV[i];
    }
}

// Bilinear upsample 2x (matches cv::resize INTER_LINEAR) and scale values by 2.0f
static void UpsampleFlow2x(const float* src, int sw, int sh, float* dst, int dw, int dh) {
    float sx = (float)sw / (float)dw;
    float sy = (float)sh / (float)dh;
    for (int y = 0; y < dh; y++) {
        float fy = (y + 0.5f) * sy - 0.5f;
        int y0 = FastFloor(fy);
        float wy = fy - y0;
        int ya = ClampI(y0, 0, sh - 1), yb = ClampI(y0 + 1, 0, sh - 1);
        const float* ra = src + (size_t)ya * sw;
        const float* rb = src + (size_t)yb * sw;
        float* o = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            float fx = (x + 0.5f) * sx - 0.5f;
            int x0 = FastFloor(fx);
            float wx = fx - x0;
            int xa = ClampI(x0, 0, sw - 1), xb = ClampI(x0 + 1, 0, sw - 1);
            float top = ra[xa] + wx * (ra[xb] - ra[xa]);
            float bot = rb[xa] + wx * (rb[xb] - rb[xa]);
            o[x] = 2.0f * (top + wy * (bot - top));
        }
    }
}

// Compute DIS optical flow from i0 to i1 (w x h uint8) and write interleaved (dx, dy)
// at resolution (outW x outH) in original w x h pixel units.
static void Calc(const uint8_t* i0, const uint8_t* i1, int w, int h,
                 float* outFlow, int outW, int outH, Workspace& ws, const Params& p = Params()) {
    ws.Prepare(w, h, p);
    memcpy(ws.pyr0[0].data(), i0, (size_t)w * h);
    memcpy(ws.pyr1[0].data(), i1, (size_t)w * h);
    for (int s = 1; s <= ws.coarsest; s++) {
        Downsample2x(ws.pyr0[s - 1].data(), w >> (s - 1), h >> (s - 1), ws.pyr0[s].data());
        Downsample2x(ws.pyr1[s - 1].data(), w >> (s - 1), h >> (s - 1), ws.pyr1[s].data());
    }
    for (int s = p.finestScale; s <= ws.coarsest; s++) {
        int wS = w >> s, hS = h >> s;
        MakeBorderReplicate(ws.pyr0[s].data(), wS, hS, ws.ext0[s].data());
        MakeBorderReplicate(ws.pyr1[s].data(), wS, hS, ws.ext1[s].data());
        SpatialGradient(ws.ext0[s].data(), wS, hS, ws.ix[s].data(), ws.iy[s].data());
    }

    for (int s = ws.coarsest; s >= p.finestScale; s--) {
        int wS = w >> s, hS = h >> s;
        int we = wS + 2 * kBorder;
        int wGrid = (wS - p.patchSize + p.patchStride - 1) / p.patchStride + 1;
        int hGrid = (hS - p.patchSize + p.patchStride - 1) / p.patchStride + 1;

        const uint8_t* i0Base = ws.ext0[s].data() + (size_t)kBorder * we + kBorder;
        const uint8_t* i1Base = ws.ext1[s].data() + (size_t)kBorder * we + kBorder;
        const int16_t* ixBase = ws.ix[s].data() + (size_t)kBorder * we + kBorder;
        const int16_t* iyBase = ws.iy[s].data() + (size_t)kBorder * we + kBorder;

        if (s == ws.coarsest) {
            memset(ws.ux.data(), 0, (size_t)wS * hS * sizeof(float));
            memset(ws.uy.data(), 0, (size_t)wS * hS * sizeof(float));
        } else {
            int pw = w >> (s + 1), ph = h >> (s + 1);
            UpsampleFlow2x(ws.prevUx.data(), pw, ph, ws.ux.data(), wS, hS);
            UpsampleFlow2x(ws.prevUy.data(), pw, ph, ws.uy.data(), wS, hS);
        }

        PrecomputeStructureTensor(ixBase, iyBase, we, wGrid, hGrid, p.patchSize, p.patchStride, p.useMeanNorm,
                                  ws.stSx.data(), ws.stSy.data(), ws.stH11.data(), ws.stH12.data(), ws.stH22.data());
        PatchInverseSearch(i0Base, i1Base, ixBase, iyBase, wS, hS, wGrid, hGrid, p, ws);
        Densification(i0Base, i1Base, wS, hS, wGrid, hGrid, p, ws);

        if (p.varIter > 0) {
            VariationalRefine(ws.pyr0[s].data(), ws.pyr1[s].data(), wS, hS, p, ws);
        }

        if (s > p.finestScale) {
            memcpy(ws.prevUx.data(), ws.ux.data(), (size_t)wS * hS * sizeof(float));
            memcpy(ws.prevUy.data(), ws.uy.data(), (size_t)wS * hS * sizeof(float));
        }
    }

    // Output scaling: match OpenCV DIS upsample (INTER_LINEAR to w x h, scaled by 2^finestScale)
    // followed by INTER_AREA downsample to outW x outH.
    int wf = w >> p.finestScale, hf = h >> p.finestScale;
    float flowScale = (float)(1 << p.finestScale);
    if (p.finestScale == 1 && outW == wf && outH == hf) {
        // Exact equivalent of INTER_LINEAR(wf->2*wf) followed by 2x2 INTER_AREA(2*wf->wf):
        // separable [1, 6, 1] / 8 with replicated borders, scaled by 2.
        float* tmpX = ws.vTmp0.data();
        float* tmpY = ws.vTmp1.data();
        for (int y = 0; y < hf; y++) {
            const float* rx = ws.ux.data() + (size_t)y * wf;
            const float* ry = ws.uy.data() + (size_t)y * wf;
            float* ox = tmpX + (size_t)y * wf;
            float* oy = tmpY + (size_t)y * wf;
            for (int x = 0; x < wf; x++) {
                int xm = x > 0 ? x - 1 : 0;
                int xp = x + 1 < wf ? x + 1 : wf - 1;
                ox[x] = 0.125f * (rx[xm] + 6.0f * rx[x] + rx[xp]);
                oy[x] = 0.125f * (ry[xm] + 6.0f * ry[x] + ry[xp]);
            }
        }
        for (int y = 0; y < hf; y++) {
            int ym = y > 0 ? y - 1 : 0;
            int yp = y + 1 < hf ? y + 1 : hf - 1;
            const float* xm = tmpX + (size_t)ym * wf, *xc = tmpX + (size_t)y * wf, *xp = tmpX + (size_t)yp * wf;
            const float* ymR = tmpY + (size_t)ym * wf, *ycR = tmpY + (size_t)y * wf, *ypR = tmpY + (size_t)yp * wf;
            float* outRow = outFlow + (size_t)y * outW * 2;
            for (int x = 0; x < wf; x++) {
                outRow[2 * x]     = flowScale * 0.125f * (xm[x] + 6.0f * xc[x] + xp[x]);
                outRow[2 * x + 1] = flowScale * 0.125f * (ymR[x] + 6.0f * ycR[x] + ypR[x]);
            }
        }
    } else {
        // General bilinear resample from (wf, hf) to (outW, outH)
        float sx = (float)wf / (float)outW;
        float sy = (float)hf / (float)outH;
        for (int y = 0; y < outH; y++) {
            float fy = (y + 0.5f) * sy - 0.5f;
            int y0 = FastFloor(fy); float wy = fy - y0;
            int ya = ClampI(y0, 0, hf - 1), yb = ClampI(y0 + 1, 0, hf - 1);
            for (int x = 0; x < outW; x++) {
                float fx = (x + 0.5f) * sx - 0.5f;
                int x0 = FastFloor(fx); float wx = fx - x0;
                int xa = ClampI(x0, 0, wf - 1), xb = ClampI(x0 + 1, 0, wf - 1);
                float u0 = ws.ux[ya * wf + xa] + wx * (ws.ux[ya * wf + xb] - ws.ux[ya * wf + xa]);
                float u1 = ws.ux[yb * wf + xa] + wx * (ws.ux[yb * wf + xb] - ws.ux[yb * wf + xa]);
                float v0 = ws.uy[ya * wf + xa] + wx * (ws.uy[ya * wf + xb] - ws.uy[ya * wf + xa]);
                float v1 = ws.uy[yb * wf + xa] + wx * (ws.uy[yb * wf + xb] - ws.uy[yb * wf + xa]);
                outFlow[(y * outW + x) * 2]     = flowScale * (u0 + wy * (u1 - u0));
                outFlow[(y * outW + x) * 2 + 1] = flowScale * (v0 + wy * (v1 - v0));
            }
        }
    }
}

// Convert premultiplied RGBA (0..1) to grayscale uint8: mean(RGB) + 0.25 * A
static inline void PremulRgbaToGray(const float* pm, int pixelCount, uint8_t* out) {
    for (int i = 0; i < pixelCount; i++) {
        const float* p = pm + (size_t)i * 4;
        float v = (p[0] + p[1] + p[2]) * (1.0f / 3.0f) + 0.25f * p[3];
        if (v < 0.0f) v = 0.0f;
        else if (v > 1.0f) v = 1.0f;
        out[i] = (uint8_t)(v * 255.0f);
    }
}

// Convert opaque RGB (0..1) to grayscale uint8: mean(RGB) + 0.25
static inline void RgbToGray(const float* rgb, int pixelCount, uint8_t* out) {
    for (int i = 0; i < pixelCount; i++) {
        const float* p = rgb + (size_t)i * 3;
        float v = (p[0] + p[1] + p[2]) * (1.0f / 3.0f) + 0.25f;
        if (v < 0.0f) v = 0.0f;
        else if (v > 1.0f) v = 1.0f;
        out[i] = (uint8_t)(v * 255.0f);
    }
}

// Quantize float flow array (count floats) into int8 with step `unit`, clamped to [-127, 127]
static inline void QuantizeFlow(const float* flow, int count, float unit, signed char* out) {
    float invUnit = 1.0f / unit;
    for (int i = 0; i < count; i++) {
        long q = lrintf(flow[i] * invUnit);
        if (q < -127) q = -127;
        else if (q > 127) q = 127;
        out[i] = (signed char)q;
    }
}

// Mean absolute Laplacian of an RGB 0..1 image (matches cv2.Laplacian(img.mean(2), CV_32F) with BORDER_REFLECT_101)
static float SharpnessRgb(const float* rgb, int n, float* grayBuf) {
    int total = n * n;
    for (int i = 0; i < total; i++) {
        const float* p = rgb + (size_t)i * 3;
        grayBuf[i] = (p[0] + p[1] + p[2]) * (1.0f / 3.0f);
    }
    double sum = 0.0;
    for (int y = 0; y < n; y++) {
        int ym = (y > 0) ? y - 1 : 1;
        int yp = (y + 1 < n) ? y + 1 : n - 2;
        const float* rm = grayBuf + (size_t)ym * n;
        const float* rc = grayBuf + (size_t)y * n;
        const float* rp = grayBuf + (size_t)yp * n;
        for (int x = 0; x < n; x++) {
            int xm = (x > 0) ? x - 1 : 1;
            int xp = (x + 1 < n) ? x + 1 : n - 2;
            float lap = rm[x] + rp[x] + rc[xm] + rc[xp] - 4.0f * rc[x];
            sum += fabsf(lap);
        }
    }
    return (float)(sum / (double)total);
}

// Mean absolute Laplacian of clipped unsharp-masked RGB: clip(pic + amount*(pic - soft), 0, 1)
static float SharpnessUnsharp(const float* pic, const float* soft, float amount, int n, float* grayBuf) {
    int total = n * n;
    for (int i = 0; i < total; i++) {
        const float* p = pic + (size_t)i * 3;
        const float* s = soft + (size_t)i * 3;
        float r = p[0] + amount * (p[0] - s[0]); r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
        float g = p[1] + amount * (p[1] - s[1]); g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
        float b = p[2] + amount * (p[2] - s[2]); b = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
        grayBuf[i] = (r + g + b) * (1.0f / 3.0f);
    }
    double sum = 0.0;
    for (int y = 0; y < n; y++) {
        int ym = (y > 0) ? y - 1 : 1;
        int yp = (y + 1 < n) ? y + 1 : n - 2;
        const float* rm = grayBuf + (size_t)ym * n;
        const float* rc = grayBuf + (size_t)y * n;
        const float* rp = grayBuf + (size_t)yp * n;
        for (int x = 0; x < n; x++) {
            int xm = (x > 0) ? x - 1 : 1;
            int xp = (x + 1 < n) ? x + 1 : n - 2;
            float lap = rm[x] + rp[x] + rc[xm] + rc[xp] - 4.0f * rc[x];
            sum += fabsf(lap);
        }
    }
    return (float)(sum / (double)total);
}

// Piecewise linear interpolation (matches np.interp)
static float Interp1(float x, const float* xp, const float* fp, int n) {
    if (x <= xp[0]) return fp[0];
    if (x >= xp[n - 1]) return fp[n - 1];
    int lo = 0, hi = n - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) >> 1;
        if (xp[mid] <= x) lo = mid; else hi = mid;
    }
    float d = xp[hi] - xp[lo];
    if (d <= 0.0f) return fp[lo];
    return fp[lo] + (fp[hi] - fp[lo]) * ((x - xp[lo]) / d);
}

// 2x cubic upsample of single-channel float image of side n, BORDER_REPLICATE
static void Up2Gray(const float* src, int n, float* tmp, float* dst) {
    const int m = 2 * n;
    for (int y = 0; y < n; y++) {
        const float* sRow = src + (size_t)y * n;
        float* tRow = tmp + (size_t)y * m;
        for (int x = 0; x < m; x++) {
            float f = x * 0.5f - 0.25f;
            int s = (int)floorf(f);
            float w[4];
            CubicWeights(f - s, w);
            tRow[x] = w[0] * sRow[ClampI(s - 1, 0, n - 1)]
                    + w[1] * sRow[ClampI(s,     0, n - 1)]
                    + w[2] * sRow[ClampI(s + 1, 0, n - 1)]
                    + w[3] * sRow[ClampI(s + 2, 0, n - 1)];
        }
    }
    for (int y = 0; y < m; y++) {
        float f = y * 0.5f - 0.25f;
        int s = (int)floorf(f);
        float w[4];
        CubicWeights(f - s, w);
        const float* r0 = tmp + (size_t)ClampI(s - 1, 0, n - 1) * m;
        const float* r1 = tmp + (size_t)ClampI(s,     0, n - 1) * m;
        const float* r2 = tmp + (size_t)ClampI(s + 1, 0, n - 1) * m;
        const float* r3 = tmp + (size_t)ClampI(s + 2, 0, n - 1) * m;
        float* dRow = dst + (size_t)y * m;
        for (int x = 0; x < m; x++) {
            dRow[x] = w[0] * r0[x] + w[1] * r1[x] + w[2] * r2[x] + w[3] * r3[x];
        }
    }
}

// 9-tap Gaussian blur sigma=1 with BORDER_REFLECT_101 on single-channel float image of side n
static void Blur1Gray(const float* src, int n, float* tmp, float* dst) {
    float k[9], sum = 0.0f;
    for (int i = 0; i < 9; i++) { float d = (float)(i - 4); k[i] = expf(-0.5f * d * d); sum += k[i]; }
    for (int i = 0; i < 9; i++) k[i] /= sum;
    auto reflect = [n](int v) { if (v < 0) v = -v; if (v >= n) v = 2 * n - 2 - v; return v; };
    for (int y = 0; y < n; y++) {
        const float* sRow = src + (size_t)y * n;
        float* tRow = tmp + (size_t)y * n;
        for (int x = 0; x < n; x++) {
            float o = 0.0f;
            for (int i = 0; i < 9; i++) o += k[i] * sRow[reflect(x + i - 4)];
            tRow[x] = o;
        }
    }
    for (int y = 0; y < n; y++) {
        const float* rows[9];
        for (int i = 0; i < 9; i++) rows[i] = tmp + (size_t)reflect(y + i - 4) * n;
        float* dRow = dst + (size_t)y * n;
        for (int x = 0; x < n; x++) {
            float v = 0.0f;
            for (int i = 0; i < 9; i++) v += k[i] * rows[i][x];
            dRow[x] = v;
        }
    }
}

static float SharpnessGray(const float* g, int n) {
    double sum = 0.0;
    for (int y = 0; y < n; y++) {
        int ym = (y > 0) ? y - 1 : 1;
        int yp = (y + 1 < n) ? y + 1 : n - 2;
        const float* rm = g + (size_t)ym * n;
        const float* rc = g + (size_t)y * n;
        const float* rp = g + (size_t)yp * n;
        for (int x = 0; x < n; x++) {
            int xm = (x > 0) ? x - 1 : 1;
            int xp = (x + 1 < n) ? x + 1 : n - 2;
            sum += fabsf(rm[x] + rp[x] + rc[xm] + rc[xp] - 4.0f * rc[x]);
        }
    }
    return (float)(sum / (double)(n * n));
}

static float SharpnessUnsharpGray(const float* pic, const float* soft, float amount, int n, float* tmp) {
    int total = n * n;
    for (int i = 0; i < total; i++) {
        float v = pic[i] + amount * (pic[i] - soft[i]);
        tmp[i] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    }
    return SharpnessGray(tmp, n);
}

static inline float SampleCubicGrayRep(const float* pic, int n, float x, float y, const CubicLut& lut) {
    int x0 = FastFloor(x), y0 = FastFloor(y);
    const float* wx = lut.w[(int)((x - x0) * 256.0f + 0.5f)];
    const float* wy = lut.w[(int)((y - y0) * 256.0f + 0.5f)];
    if (x0 >= 1 && x0 + 2 < n && y0 >= 1 && y0 + 2 < n) {
        const float* row = pic + (size_t)(y0 - 1) * n + (x0 - 1);
#if FLOW_DIS_SSE2
        __m128 acc = _mm_mul_ps(_mm_set1_ps(wy[0]), _mm_loadu_ps(row));
        acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[1]), _mm_loadu_ps(row + n)));
        acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[2]), _mm_loadu_ps(row + 2 * n)));
        acc = _mm_add_ps(acc, _mm_mul_ps(_mm_set1_ps(wy[3]), _mm_loadu_ps(row + 3 * n)));
        __m128 prod = _mm_mul_ps(acc, _mm_loadu_ps(wx));
        __m128 shuf = _mm_shuffle_ps(prod, prod, _MM_SHUFFLE(2, 3, 0, 1));
        __m128 sums = _mm_add_ps(prod, shuf);
        shuf = _mm_movehl_ps(shuf, sums);
        return _mm_cvtss_f32(_mm_add_ss(sums, shuf));
#else
        float o = 0.0f;
        for (int j = 0; j < 4; j++, row += n)
            o += wy[j] * (wx[0] * row[0] + wx[1] * row[1] + wx[2] * row[2] + wx[3] * row[3]);
        return o;
#endif
    }
    int xs[4] = { ClampI(x0 - 1, 0, n - 1), ClampI(x0, 0, n - 1), ClampI(x0 + 1, 0, n - 1), ClampI(x0 + 2, 0, n - 1) };
    float o = 0.0f;
    for (int j = 0; j < 4; j++) {
        const float* row = pic + (size_t)ClampI(y0 - 1 + j, 0, n - 1) * n;
        o += wy[j] * (wx[0] * row[xs[0]] + wx[1] * row[xs[1]] + wx[2] * row[xs[2]] + wx[3] * row[xs[3]]);
    }
    return o;
}

// Compute forward and backward quantized flow for one frame pair.
static void BuildHudFlowPair(const uint8_t* g0, const uint8_t* g1, int cell, int res, float unit,
                             signed char* fwOut, signed char* bwOut, float* flowTmp, Workspace& ws, const Params& p = Params()) {
    Calc(g0, g1, cell, cell, flowTmp, res, res, ws, p);
    QuantizeFlow(flowTmp, res * res * 2, unit, fwOut);
    Calc(g1, g0, cell, cell, flowTmp, res, res, ws, p);
    QuantizeFlow(flowTmp, res * res * 2, unit, bwOut);
}

// Smooth cubic Hermite interpolation on strictly increasing knots xp[0..n-1]
static float InterpCubicHermite(float x, const float* xp, const float* fp, int n) {
    if (x <= xp[0]) return fp[0];
    if (x >= xp[n - 1]) return fp[n - 1];
    float h[16], d[16], m[17];
    for (int i = 0; i < n - 1; i++) {
        h[i] = xp[i + 1] - xp[i];
        d[i] = h[i] > 1e-12f ? (fp[i + 1] - fp[i]) / h[i] : 0.0f;
    }
    m[0] = ((2.0f * h[0] + h[1]) * d[0] - h[0] * d[1]) / (h[0] + h[1]);
    m[n - 1] = ((2.0f * h[n - 2] + h[n - 3]) * d[n - 2] - h[n - 2] * d[n - 3]) / (h[n - 2] + h[n - 3]);
    for (int i = 1; i < n - 1; i++) m[i] = 0.5f * (d[i - 1] + d[i]);
    int lo = 0, hi = n - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) >> 1;
        if (xp[mid] <= x) lo = mid; else hi = mid;
    }
    float t = (x - xp[lo]) / h[lo];
    float t2 = t * t, t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * fp[lo]
         + (t3 - 2.0f * t2 + t) * h[lo] * m[lo]
         + (-2.0f * t3 + 3.0f * t2) * fp[lo + 1]
         + (t3 - t2) * h[lo] * m[lo + 1];
}

struct CausticTableWorkspace {
    std::vector<float> fwdBig, bwdBig;
    std::vector<float> prevPic, curPic, blurTmp, softPic, sharpTmp;
    void Prepare(int cell) {
        int big = 2 * cell;
        size_t big2 = (size_t)big * big * 2;
        size_t cellPx = (size_t)cell * cell;
        if (fwdBig.size() != big2) {
            fwdBig.resize(big2);
            bwdBig.resize(big2);
            prevPic.resize(cellPx);
            curPic.resize(cellPx);
            blurTmp.resize(cellPx);
            softPic.resize(cellPx);
            sharpTmp.resize(cellPx);
        }
    }
};

// Compute caustic retime and sharpen tables for one pair from its quantized flow and 2x-upsampled luminance cells.
// Uses nEval evenly spaced single-channel warps (default 5: 3 interior warps) and cubic Hermite interpolation to `samples` (65).
static void ComputeCausticPairTables(const float* bigA, const float* bigB,
                                     const float* realA, const float* realB,
                                     float sharpA, float sharpB,
                                     const signed char* fwQ, const signed char* bwQ,
                                     int cell, int res, float unit, int samples,
                                     float* retimeOut, float* sharpenOut,
                                     CausticTableWorkspace& tws,
                                     int nEval = 5) {
    tws.Prepare(cell);
    const int big = 2 * cell;
    const size_t cellPx = (size_t)cell * cell;
    const float flowScale = (float)res / (float)big;
    const float flowUnit = unit * 2.0f;

    float* fwdBig = tws.fwdBig.data();
    float* bwdBig = tws.bwdBig.data();
    for (int y = 0; y < big; y++) {
        float fy = (y + 0.5f) * flowScale - 0.5f;
        int y0 = FastFloor(fy); float wy = fy - y0;
        int ya = ClampI(y0, 0, res - 1), yb = ClampI(y0 + 1, 0, res - 1);
        float omwy = 1.0f - wy;
        for (int x = 0; x < big; x++) {
            float fx = (x + 0.5f) * flowScale - 0.5f;
            int x0 = FastFloor(fx); float wx = fx - x0;
            int xa = ClampI(x0, 0, res - 1), xb = ClampI(x0 + 1, 0, res - 1);
            float omwx = 1.0f - wx;
            float w00 = flowUnit * omwy * omwx, w01 = flowUnit * omwy * wx;
            float w10 = flowUnit * wy * omwx,   w11 = flowUnit * wy * wx;
            size_t o = ((size_t)y * big + x) * 2;
            size_t i00 = ((size_t)ya * res + xa) * 2, i01 = ((size_t)ya * res + xb) * 2;
            size_t i10 = ((size_t)yb * res + xa) * 2, i11 = ((size_t)yb * res + xb) * 2;
            fwdBig[o]     = w00 * fwQ[i00]     + w01 * fwQ[i01]     + w10 * fwQ[i10]     + w11 * fwQ[i11];
            fwdBig[o + 1] = w00 * fwQ[i00 + 1] + w01 * fwQ[i01 + 1] + w10 * fwQ[i10 + 1] + w11 * fwQ[i11 + 1];
            bwdBig[o]     = w00 * bwQ[i00]     + w01 * bwQ[i01]     + w10 * bwQ[i10]     + w11 * bwQ[i11];
            bwdBig[o + 1] = w00 * bwQ[i00 + 1] + w01 * bwQ[i01 + 1] + w10 * bwQ[i10 + 1] + w11 * bwQ[i11 + 1];
        }
    }

    float uEval[17], cum[17], amEval[17], steps[16];
    for (int i = 0; i < nEval; i++) { uEval[i] = (float)i / (float)(nEval - 1); amEval[i] = 0.0f; }

    float* prevPic = tws.prevPic.data();
    float* curPic = tws.curPic.data();
    float* blurTmp = tws.blurTmp.data();
    float* softPic = tws.softPic.data();
    float* sharpTmp = tws.sharpTmp.data();
    memcpy(prevPic, realA, cellPx * sizeof(float));

    const float wantSharp = 0.5f * (sharpA + sharpB);
    const CubicLut& lut = GetCubicLut();

    for (int i = 1; i < nEval; i++) {
        if (i == nEval - 1) {
            memcpy(curPic, realB, cellPx * sizeof(float));
        } else {
            float t = uEval[i], omt = 1.0f - t;
            memset(curPic, 0, cellPx * sizeof(float));
            for (int y = 0; y < big; y++) {
                float* dstRow = curPic + (size_t)(y >> 1) * cell;
                const float* fRow = fwdBig + (size_t)y * big * 2;
                const float* bRow = bwdBig + (size_t)y * big * 2;
                float fy = (float)y;
                for (int x = 0; x < big; x++) {
                    float fx = (float)x;
                    float fa = SampleCubicGrayRep(bigA, big, fx + t * bRow[2 * x], fy + t * bRow[2 * x + 1], lut);
                    float fb = SampleCubicGrayRep(bigB, big, fx + omt * fRow[2 * x], fy + omt * fRow[2 * x + 1], lut);
                    dstRow[x >> 1] += 0.25f * (omt * fa + t * fb);
                }
            }
            for (size_t p = 0; p < cellPx; p++) {
                float v = curPic[p];
                curPic[p] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            }

            Blur1Gray(curPic, cell, blurTmp, softPic);
            float amount = 0.0f;
            for (int it = 0; it < 3; it++) {
                float s0 = SharpnessUnsharpGray(curPic, softPic, amount, cell, sharpTmp);
                float s1 = SharpnessUnsharpGray(curPic, softPic, amount + 0.1f, cell, sharpTmp);
                if (s1 - s0 < 1e-6f) break;
                amount = amount + 0.1f * (wantSharp - s0) / (s1 - s0);
                if (amount < 0.0f) amount = 0.0f;
            }
            amEval[i] = amount;
        }

        double diffSum = 0.0;
        for (size_t p = 0; p < cellPx; p++) diffSum += fabsf(curPic[p] - prevPic[p]);
        steps[i - 1] = (float)(diffSum / (double)cellPx);
        memcpy(prevPic, curPic, cellPx * sizeof(float));
    }

    double totalStep = 0.0;
    for (int i = 0; i < nEval - 1; i++) totalStep += steps[i];
    cum[0] = 0.0f;
    double acc = 0.0;
    for (int i = 0; i < nEval - 1; i++) {
        acc += steps[i];
        cum[i + 1] = totalStep > 1e-12 ? (float)(acc / totalStep) : uEval[i + 1];
    }
    cum[nEval - 1] = 1.0f;

    for (int i = 0; i < samples; i++) {
        float u = (float)i / (float)(samples - 1);
        float t = (i == 0) ? 0.0f : (i == samples - 1 ? 1.0f : InterpCubicHermite(u, cum, uEval, nEval));
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        retimeOut[i] = t;
        float sh = (i == 0 || i == samples - 1) ? 0.0f : InterpCubicHermite(t, uEval, amEval, nEval);
        sharpenOut[i] = sh < 0.0f ? 0.0f : sh;
    }
}

}  // namespace FlowDis
