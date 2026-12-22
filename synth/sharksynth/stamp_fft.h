/* stamp_fft.h - sharksynth: the Fourier transforms of the stamp synth (stamp.h), AVX2.
 *
 * Real signals of 1024, 4096 or 16384 samples. Real and imaginary parts are in separate arrays, as the synth needs them. A real signal of 2M samples is
 * transformed as M complex numbers (even samples: real, odd: imaginary) and taken apart afterwards. M is 8 * 4^n: one pass of 8-point transforms, whose
 * results are written in groups of 8, then passes of 4-point transforms on whole vectors (Stockham: the order comes out right by itself).
 */
#ifndef SHARKSYNTH_STAMP_FFT_H
#define SHARKSYNTH_STAMP_FFT_H

#include <immintrin.h>

#define FFT_AVX __attribute__((target("avx2,fma")))
#define FFT_INLINE FFT_AVX static inline __attribute__((always_inline))

typedef struct {
    int m;            /* complex numbers: half the samples */
    float *first;     /* factors of the first pass: for each vector 7 x (re, im) */
    float *passes;    /* and of the others: for each group 3 x (re, im) */
    float *splitRe, *splitIm; /* exp(-i pi k / m) */
} StampFft;

#ifdef SYNTH_LIVE
static void stampFftFree(StampFft *f) {
    alignedFree(f->first);
    alignedFree(f->passes);
    alignedFree(f->splitRe);
    alignedFree(f->splitIm);
}
#endif

/* `alloc` returns 32-byte aligned room for that many floats, with some to spare */
static void stampFftInit(StampFft *f, int samples, float *(*alloc)(size_t)) {
    const double tau = 6.283185307179586;
    int m = f->m = samples / 2, groups = 0;
    f->first = alloc(m / 8 * 14);
    for (int p = 0; p < m / 8; p++) {
        for (int j = 1; j < 8; j++) {
            float *w = f->first + (p / 8 * 14 + (j - 1) * 2) * 8 + p % 8;
            w[0] = (float)cos(tau * j * p / m);
            w[8] = (float)-sin(tau * j * p / m);
        }
    }
    for (int n = m / 8; n > 1; n /= 4) groups += n / 4;
    float *w = f->passes = alloc(groups * 6);
    for (int n = m / 8; n > 1; n /= 4) {
        for (int p = 0; p < n / 4; p++) {
            for (int j = 1; j < 4; j++) {
                *w++ = (float)cos(tau * j * p / n);
                *w++ = (float)-sin(tau * j * p / n);
            }
        }
    }
    f->splitRe = alloc(m + 8);
    f->splitIm = alloc(m + 8);
    for (int k = 0; k <= m; k++) {
        f->splitRe[k] = (float)cos(tau * 0.5 * k / m);
        f->splitIm[k] = (float)-sin(tau * 0.5 * k / m);
    }
}

FFT_INLINE void fftTranspose(__m256 *r) {
    __m256 a0 = _mm256_unpacklo_ps(r[0], r[1]), a1 = _mm256_unpackhi_ps(r[0], r[1]), a2 = _mm256_unpacklo_ps(r[2], r[3]), a3 = _mm256_unpackhi_ps(r[2], r[3]);
    __m256 a4 = _mm256_unpacklo_ps(r[4], r[5]), a5 = _mm256_unpackhi_ps(r[4], r[5]), a6 = _mm256_unpacklo_ps(r[6], r[7]), a7 = _mm256_unpackhi_ps(r[6], r[7]);
    __m256 b0 = _mm256_shuffle_ps(a0, a2, 0x44), b1 = _mm256_shuffle_ps(a0, a2, 0xEE), b2 = _mm256_shuffle_ps(a1, a3, 0x44), b3 = _mm256_shuffle_ps(a1, a3, 0xEE);
    __m256 b4 = _mm256_shuffle_ps(a4, a6, 0x44), b5 = _mm256_shuffle_ps(a4, a6, 0xEE), b6 = _mm256_shuffle_ps(a5, a7, 0x44), b7 = _mm256_shuffle_ps(a5, a7, 0xEE);
    r[0] = _mm256_permute2f128_ps(b0, b4, 0x20); r[1] = _mm256_permute2f128_ps(b1, b5, 0x20);
    r[2] = _mm256_permute2f128_ps(b2, b6, 0x20); r[3] = _mm256_permute2f128_ps(b3, b7, 0x20);
    r[4] = _mm256_permute2f128_ps(b0, b4, 0x31); r[5] = _mm256_permute2f128_ps(b1, b5, 0x31);
    r[6] = _mm256_permute2f128_ps(b2, b6, 0x31); r[7] = _mm256_permute2f128_ps(b3, b7, 0x31);
}

/* The 8-point pass. halfZero: the second half of the input is known to be zero and is not read. */
FFT_INLINE void fftFirstPass(const StampFft *f, const float *re, const float *im, float *outRe, float *outIm, int halfZero) {
    const int step = f->m / 8;
    const __m256 h = _mm256_set1_ps(0.70710678f);
    for (int p = 0; p < step; p += 8) {
        __m256 r[8], i[8], sr[4], si[4], dr[4], di[4];
        for (int j = 0; j < 4; j++) {
            __m256 ar = _mm256_loadu_ps(re + p + j * step), ai = _mm256_loadu_ps(im + p + j * step);
            if (halfZero) {
                sr[j] = dr[j] = ar;
                si[j] = di[j] = ai;
            } else {
                __m256 br = _mm256_loadu_ps(re + p + (j + 4) * step), bi = _mm256_loadu_ps(im + p + (j + 4) * step);
                sr[j] = _mm256_add_ps(ar, br); si[j] = _mm256_add_ps(ai, bi);
                dr[j] = _mm256_sub_ps(ar, br); di[j] = _mm256_sub_ps(ai, bi);
            }
        }
        /* even results: 4-point transform of the sums */
        __m256 ar = _mm256_add_ps(sr[0], sr[2]), ai = _mm256_add_ps(si[0], si[2]), br = _mm256_sub_ps(sr[0], sr[2]), bi = _mm256_sub_ps(si[0], si[2]);
        __m256 cr = _mm256_add_ps(sr[1], sr[3]), ci = _mm256_add_ps(si[1], si[3]), er = _mm256_sub_ps(sr[1], sr[3]), ei = _mm256_sub_ps(si[1], si[3]);
        r[0] = _mm256_add_ps(ar, cr); i[0] = _mm256_add_ps(ai, ci);
        r[4] = _mm256_sub_ps(ar, cr); i[4] = _mm256_sub_ps(ai, ci);
        r[2] = _mm256_add_ps(br, ei); i[2] = _mm256_sub_ps(bi, er);
        r[6] = _mm256_sub_ps(br, ei); i[6] = _mm256_add_ps(bi, er);
        /* odd results: of the differences, turned by 0, 45, 90 and 135 degrees */
        __m256 t1r = _mm256_mul_ps(h, _mm256_add_ps(dr[1], di[1])), t1i = _mm256_mul_ps(h, _mm256_sub_ps(di[1], dr[1]));
        __m256 t2r = di[2], t2i = _mm256_sub_ps(_mm256_setzero_ps(), dr[2]);
        __m256 t3r = _mm256_mul_ps(h, _mm256_sub_ps(di[3], dr[3])), t3i = _mm256_sub_ps(_mm256_setzero_ps(), _mm256_mul_ps(h, _mm256_add_ps(dr[3], di[3])));
        ar = _mm256_add_ps(dr[0], t2r); ai = _mm256_add_ps(di[0], t2i); br = _mm256_sub_ps(dr[0], t2r); bi = _mm256_sub_ps(di[0], t2i);
        cr = _mm256_add_ps(t1r, t3r); ci = _mm256_add_ps(t1i, t3i); er = _mm256_sub_ps(t1r, t3r); ei = _mm256_sub_ps(t1i, t3i);
        r[1] = _mm256_add_ps(ar, cr); i[1] = _mm256_add_ps(ai, ci);
        r[5] = _mm256_sub_ps(ar, cr); i[5] = _mm256_sub_ps(ai, ci);
        r[3] = _mm256_add_ps(br, ei); i[3] = _mm256_sub_ps(bi, er);
        r[7] = _mm256_sub_ps(br, ei); i[7] = _mm256_add_ps(bi, er);
        const float *w = f->first + p * 14;
        for (int j = 1; j < 8; j++, w += 16) {
            __m256 wr = _mm256_loadu_ps(w), wi = _mm256_loadu_ps(w + 8), x = r[j];
            r[j] = _mm256_fmsub_ps(x, wr, _mm256_mul_ps(i[j], wi));
            i[j] = _mm256_fmadd_ps(x, wi, _mm256_mul_ps(i[j], wr));
        }
        fftTranspose(r);
        fftTranspose(i);
        for (int j = 0; j < 8; j++) {
            _mm256_storeu_ps(outRe + (p + j) * 8, r[j]);
            _mm256_storeu_ps(outIm + (p + j) * 8, i[j]);
        }
    }
}

/* The 4-point passes. a holds the result of the first pass, b is room; returns which of the two holds the result (0: a). */
FFT_AVX static int fftPasses(const StampFft *f, float *aRe, float *aIm, float *bRe, float *bIm) {
    const float *w = f->passes;
    int swapped = 0;
    for (int n = f->m / 8, s = 8; n > 1; n /= 4, s *= 4, swapped = !swapped) {
        int q = n / 4 * s;
        for (int p = 0; p < n / 4; p++, w += 6) {
            const float *xr = aRe + p * s, *xi = aIm + p * s;
            float *yr = bRe + 4 * p * s, *yi = bIm + 4 * p * s;
            __m256 w1r = _mm256_set1_ps(w[0]), w1i = _mm256_set1_ps(w[1]), w2r = _mm256_set1_ps(w[2]), w2i = _mm256_set1_ps(w[3]), w3r = _mm256_set1_ps(w[4]), w3i = _mm256_set1_ps(w[5]);
            for (int k = 0; k < s; k += 8) {
                __m256 r0 = _mm256_loadu_ps(xr + k), r1 = _mm256_loadu_ps(xr + q + k), r2 = _mm256_loadu_ps(xr + 2 * q + k), r3 = _mm256_loadu_ps(xr + 3 * q + k);
                __m256 i0 = _mm256_loadu_ps(xi + k), i1 = _mm256_loadu_ps(xi + q + k), i2 = _mm256_loadu_ps(xi + 2 * q + k), i3 = _mm256_loadu_ps(xi + 3 * q + k);
                __m256 ar = _mm256_add_ps(r0, r2), ai = _mm256_add_ps(i0, i2), br = _mm256_sub_ps(r0, r2), bi = _mm256_sub_ps(i0, i2);
                __m256 cr = _mm256_add_ps(r1, r3), ci = _mm256_add_ps(i1, i3), dr = _mm256_sub_ps(r1, r3), di = _mm256_sub_ps(i1, i3);
                _mm256_storeu_ps(yr + k, _mm256_add_ps(ar, cr));
                _mm256_storeu_ps(yi + k, _mm256_add_ps(ai, ci));
                __m256 t1r = _mm256_add_ps(br, di), t1i = _mm256_sub_ps(bi, dr), t2r = _mm256_sub_ps(ar, cr), t2i = _mm256_sub_ps(ai, ci), t3r = _mm256_sub_ps(br, di), t3i = _mm256_add_ps(bi, dr);
                if (n > 4) {
                    __m256 x = t1r;
                    t1r = _mm256_fmsub_ps(x, w1r, _mm256_mul_ps(t1i, w1i)); t1i = _mm256_fmadd_ps(x, w1i, _mm256_mul_ps(t1i, w1r));
                    x = t2r;
                    t2r = _mm256_fmsub_ps(x, w2r, _mm256_mul_ps(t2i, w2i)); t2i = _mm256_fmadd_ps(x, w2i, _mm256_mul_ps(t2i, w2r));
                    x = t3r;
                    t3r = _mm256_fmsub_ps(x, w3r, _mm256_mul_ps(t3i, w3i)); t3i = _mm256_fmadd_ps(x, w3i, _mm256_mul_ps(t3i, w3r));
                }
                _mm256_storeu_ps(yr + s + k, t1r); _mm256_storeu_ps(yi + s + k, t1i);
                _mm256_storeu_ps(yr + 2 * s + k, t2r); _mm256_storeu_ps(yi + 2 * s + k, t2i);
                _mm256_storeu_ps(yr + 3 * s + k, t3r); _mm256_storeu_ps(yi + 3 * s + k, t3i);
            }
        }
        float *t = aRe; aRe = bRe; bRe = t;
        t = aIm; aIm = bIm; bIm = t;
    }
    return swapped;
}

FFT_INLINE __m256 fftBackwards(const float *p) { /* p[0], p[-1], ... p[-7] */
    return _mm256_permutevar8x32_ps(_mm256_loadu_ps(p - 7), _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0));
}

/* Spectrum of m samples followed by m zeros: bins 0 .. bins-1, bins up to m + 1. re and im need room for the next multiple of 8. work: 4 m + 64 floats, aligned. */
FFT_AVX static void stampFftForward(const StampFft *f, const float *x, float *re, float *im, int bins, float *work) {
    const int m = f->m, room = m + 16;
    float *ar = work, *ai = ar + room, *br = ai + room, *bi = br + room;
    for (int k = 0; k < m / 2; k += 8) {
        __m256 a = _mm256_loadu_ps(x + 2 * k), b = _mm256_loadu_ps(x + 2 * k + 8);
        __m256 lo = _mm256_permute2f128_ps(a, b, 0x20), hi = _mm256_permute2f128_ps(a, b, 0x31);
        _mm256_storeu_ps(br + k, _mm256_shuffle_ps(lo, hi, 0x88));
        _mm256_storeu_ps(bi + k, _mm256_shuffle_ps(lo, hi, 0xDD));
    }
    fftFirstPass(f, br, bi, ar, ai, 1);
    if (fftPasses(f, ar, ai, br, bi)) { ar = br; ai = bi; }
    ar[m] = ar[0];
    ai[m] = ai[0];
    const __m256 half = _mm256_set1_ps(0.5f);
    for (int k = 0; k < bins && k < m; k += 8) {
        __m256 zr = _mm256_loadu_ps(ar + k), zi = _mm256_loadu_ps(ai + k), yr = fftBackwards(ar + m - k), yi = fftBackwards(ai + m - k);
        __m256 er = _mm256_add_ps(zr, yr), ei = _mm256_sub_ps(zi, yi), dr = _mm256_sub_ps(zr, yr), di = _mm256_add_ps(zi, yi); /* even samples: e / 2, odd: d / 2i */
        __m256 wr = _mm256_loadu_ps(f->splitRe + k), wi = _mm256_loadu_ps(f->splitIm + k);
        __m256 or = _mm256_fmadd_ps(di, wr, _mm256_mul_ps(dr, wi)), oi = _mm256_fmsub_ps(di, wi, _mm256_mul_ps(dr, wr));
        _mm256_storeu_ps(re + k, _mm256_mul_ps(half, _mm256_add_ps(er, or)));
        _mm256_storeu_ps(im + k, _mm256_mul_ps(half, _mm256_add_ps(ei, oi)));
    }
    if (bins > m) {
        re[m] = ar[0] - ai[0];
        im[m] = 0.f;
    }
}

/* 2 m samples from bins 0 .. m, times 2 m */
FFT_AVX static void stampFftInverse(const StampFft *f, const float *re, const float *im, float *x, float *work) {
    const int m = f->m, room = m + 16;
    float *ar = work, *ai = ar + room, *br = ai + room, *bi = br + room;
    for (int k = 0; k < m; k += 8) {
        __m256 zr = _mm256_loadu_ps(re + k), zi = _mm256_loadu_ps(im + k), yr = fftBackwards(re + m - k), yi = fftBackwards(im + m - k);
        __m256 er = _mm256_add_ps(zr, yr), ei = _mm256_sub_ps(zi, yi), dr = _mm256_sub_ps(zr, yr), di = _mm256_add_ps(zi, yi);
        __m256 wr = _mm256_loadu_ps(f->splitRe + k), wi = _mm256_loadu_ps(f->splitIm + k);
        __m256 or = _mm256_fmadd_ps(dr, wr, _mm256_mul_ps(di, wi)), oi = _mm256_fmsub_ps(di, wr, _mm256_mul_ps(dr, wi)); /* times the conjugate */
        _mm256_storeu_ps(br + k, _mm256_sub_ps(er, oi));
        _mm256_storeu_ps(bi + k, _mm256_add_ps(ei, or));
    }
    /* backwards transform: the forward one with real and imaginary parts swapped */
    fftFirstPass(f, bi, br, ai, ar, 0);
    if (fftPasses(f, ai, ar, bi, br)) { ar = br; ai = bi; }
    for (int k = 0; k < m; k += 8) {
        __m256 a = _mm256_loadu_ps(ar + k), b = _mm256_loadu_ps(ai + k), lo = _mm256_unpacklo_ps(a, b), hi = _mm256_unpackhi_ps(a, b);
        _mm256_storeu_ps(x + 2 * k, _mm256_permute2f128_ps(lo, hi, 0x20));
        _mm256_storeu_ps(x + 2 * k + 8, _mm256_permute2f128_ps(lo, hi, 0x31));
    }
}

#endif /* SHARKSYNTH_STAMP_FFT_H */
