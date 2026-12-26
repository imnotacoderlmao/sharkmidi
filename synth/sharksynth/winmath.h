// winmath.h - powf, expf, logf, log2f and log10f for windows. include it before anything that uses them
//
// what MinGW links for these is often made for the x87 (pow by way of long double, 50 - 100 ns), and every voice needs some in every block. glibc has fast ones,
// so on linux nothing is changed. these work the same way as glibc's: in double, with a small table, and are rounded to float only at the end
#ifndef SHARKSYNTH_WINMATH_H
#define SHARKSYNTH_WINMATH_H
#include <math.h>
#if defined(_WIN32) || defined(WINMATH_TEST)
#include <stdint.h>
#include <string.h>

// log2 of a positive normal number, by its bits. it is z * 2^k, and z = (1 + r) / inverse[i]
static inline double winmath_log2(uint32_t bits)
{
    static const double inverse[16] = {
        0x1.661ec6a5122f9p+0, 0x1.571ed3c506b3ap+0, 0x1.49539e3b2d067p+0, 0x1.3c995a47babe7p+0,
        0x1.30d190130d190p+0, 0x1.25e22708092f1p+0, 0x1.1bb4a4046ed29p+0, 0x1.12358e75d3033p+0,
        0x1.0953f39010954p+0, 0x1.0000000000000p+0, 0x1.e573ac901e574p-1, 0x1.ca4b3055ee191p-1,
        0x1.b2036406c80d9p-1, 0x1.9c2d14ee4a102p-1, 0x1.886e5f0abb04ap-1, 0x1.767dce434a9b1p-1};
    static const double log[16] = { // -log2(inverse)
        -0x1.efec61b011f85p-2, -0x1.b0b67f4f46812p-2, -0x1.7418acebbf18fp-2, -0x1.39de8e1559f6ep-2,
        -0x1.01d9bbcfa61d4p-2, -0x1.97c1cb13c7ec0p-3, -0x1.2f9e32d5bfdd1p-3, -0x1.960caf9abb7c1p-4,
        -0x1.a6f9c377dd31dp-5, 0x0.0p+0, 0x1.3aa2fdd27f1bfp-4, 0x1.476a9f983f74dp-3,
        0x1.e840be74e6a4dp-3, 0x1.406463b1b0448p-2, 0x1.88e9c72e0b224p-2, 0x1.ce0a4923a587dp-2};
    const uint32_t from = bits - 0x3f330000u, i = from >> 19 & 15, whole = from & 0xff800000u, zBits = bits - whole;
    float z;
    memcpy(&z, &zBits, 4);
    const double r = z * inverse[i] - 1.0, r2 = r * r; // at most 0.032
    const double high = (-0x1.71547652b82fep-2 + r * 0x1.2776c50ef9bfep-2) + r2 * (-0x1.ec709dc3a03fdp-3 + r * 0x1.a61762a7aded9p-3);
    return (log[i] + ((int32_t)whole >> 23)) + (r * 0x1.71547652b82fep+0 + r2 * ((-0x1.71547652b82fep-1 + r * 0x1.ec709dc3a03fdp-2) + r2 * high));
}

// 2^x for x from -126 to 128
static inline double winmath_exp2(double x)
{
    static const uint64_t power[32] = { // the bits of 2^(i/32), without i in the exponent
        0x3ff0000000000000u, 0x3fefd9b0d3158574u, 0x3fefb5586cf9890fu, 0x3fef9301d0125b51u,
        0x3fef72b83c7d517bu, 0x3fef54873168b9aau, 0x3fef387a6e756238u, 0x3fef1e9df51fdee1u,
        0x3fef06fe0a31b715u, 0x3feef1a7373aa9cbu, 0x3feedea64c123422u, 0x3feece086061892du,
        0x3feebfdad5362a27u, 0x3feeb42b569d4f82u, 0x3feeab07dd485429u, 0x3feea47eb03a5585u,
        0x3feea09e667f3bcdu, 0x3fee9f75e8ec5f74u, 0x3feea11473eb0187u, 0x3feea589994cce13u,
        0x3feeace5422aa0dbu, 0x3feeb737b0cdc5e5u, 0x3feec49182a3f090u, 0x3feed503b23e255du,
        0x3feee89f995ad3adu, 0x3feeff76f2fb5e47u, 0x3fef199bdd85529cu, 0x3fef3720dcef9069u,
        0x3fef5818dcfba487u, 0x3fef7c97337b9b5fu, 0x3fefa4afa2a490dau, 0x3fefd0765b6e4540u};
    const double shift = 0x1.8p47; // added to x, the lowest bits are x in 1/32
    double near32 = x + shift, scale;
    uint64_t k;
    memcpy(&k, &near32, 8);
    near32 -= shift;
    const double r = x - near32, r2 = r * r;
    k = power[k & 31] + (k << 47);
    memcpy(&scale, &k, 8);
    return scale * (1.0 + (r * 0x1.62e42fefa39efp-1 + r2 * ((0x1.ebfbdff82c58fp-3 + r * 0x1.c6b08d704a0c0p-5) + r2 * 0x1.3b2ab6fba4e77p-7)));
}

#define WINMATH_NORMAL(bits) ((bits) - 0x00800000u < 0x7f000000u) // positive, no denormal, not infinite

// what they are not made for goes to the ones of the compiler (the name in brackets, that is not the macro)
static inline float winmath_powf(float x, float y)
{
    uint32_t bits;
    memcpy(&bits, &x, 4);
    if (__builtin_expect(WINMATH_NORMAL(bits), 1))
    {
        const double e = y * winmath_log2(bits);
        if (__builtin_expect(e > -126.0 && e < 127.99, 1)) return (float)winmath_exp2(e);
    }
    return (powf)(x, y);
}
static inline float winmath_expf(float x)
{
    if (__builtin_expect(x > -87.0f && x < 88.0f, 1)) return (float)winmath_exp2(x * 0x1.71547652b82fep+0);
    return x < -104.0f ? 0.0f : (expf)(x);
}
#define WINMATH_LOG(name, factor) \
    static inline float winmath_##name(float x) \
    { \
        uint32_t bits; \
        memcpy(&bits, &x, 4); \
        return __builtin_expect(WINMATH_NORMAL(bits), 1) ? (float)(winmath_log2(bits) * (factor)) : (name)(x); \
    }
WINMATH_LOG(log2f, 1.0)
WINMATH_LOG(logf, 0x1.62e42fefa39efp-1)
WINMATH_LOG(log10f, 0x1.34413509f79ffp-2)

// constants are still worked out by the compiler
#define powf(x, y) (__builtin_constant_p(x) && __builtin_constant_p(y) ? __builtin_powf(x, y) : winmath_powf(x, y))
#define expf(x)    (__builtin_constant_p(x) ? __builtin_expf(x) : winmath_expf(x))
#define log2f(x)   (__builtin_constant_p(x) ? __builtin_log2f(x) : winmath_log2f(x))
#define logf(x)    (__builtin_constant_p(x) ? __builtin_logf(x) : winmath_logf(x))
#define log10f(x)  (__builtin_constant_p(x) ? __builtin_log10f(x) : winmath_log10f(x))
#endif
#endif
