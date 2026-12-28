/**
 * @file ConstMath.cpp
 * @brief foolc's own floating-point functions, for `constx` evaluation of `@std:math` (`constx T: f64 = sin(0.5);`).
 *
 * The host's C library is never called for these: its results differ between platforms, and a constant must be the same on
 * every machine that builds the program. Every function here uses only IEEE operations that are exact everywhere (`+ - * /`,
 * `sqrt`, `fma`, `ldexp`, `floor` and the like), with contraction off, so the results are bit-for-bit the same on every host.
 *
 * `exp`, `log`, `sin`, `cos` and `atan` are ports of FreeBSD's msun (originally Sun's fdlibm: "Developed at SunPro, a Sun
 * Microsystems, Inc. business. Permission to use, copy, modify, and distribute this software is freely granted, provided that
 * this notice is preserved."); the others are built on them. They are within an ulp or two of the exact result, so a folded
 * value may differ in the last bit from the same call made at run time through the target's C library.
 */
module;

#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

module fool.sema;

namespace fool {

namespace {

uint32_t high_word(double x) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof bits);
    return static_cast<uint32_t>(bits >> 32);
}

uint32_t low_word(double x) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof bits);
    return static_cast<uint32_t>(bits);
}

double with_high_word(double x, uint32_t high) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof bits);
    bits = (static_cast<uint64_t>(high) << 32) | (bits & 0xffffffffu);
    std::memcpy(&x, &bits, sizeof bits);
    return x;
}

// e_exp.c
double port_exp(double x) {
    constexpr double half[2] = {0.5, -0.5};
    constexpr double o_threshold = 7.09782712893383973096e+02;
    constexpr double u_threshold = -7.45133219101941108420e+02;
    constexpr double ln2_hi[2] = {6.93147180369123816490e-01, -6.93147180369123816490e-01};
    constexpr double ln2_lo[2] = {1.90821492927058770002e-10, -1.90821492927058770002e-10};
    constexpr double inv_ln2 = 1.44269504088896338700e+00;
    constexpr double P1 = 1.66666666666666019037e-01, P2 = -2.77777777770155933842e-03, P3 = 6.61375632143793436117e-05,
                     P4 = -1.65339022054652515390e-06, P5 = 4.13813679705723846039e-08;
    if (std::isnan(x)) return x;
    if (x > o_threshold) return HUGE_VAL;
    if (x < u_threshold) return 0.0;
    const uint32_t hx = high_word(x) & 0x7fffffffu;
    const int sign = static_cast<int>(high_word(x) >> 31);
    double hi = 0.0, lo = 0.0;
    int k = 0;
    if (hx > 0x3fd62e42u) {   // |x| > 0.5 ln2
        if (hx < 0x3ff0a2b2u) {   // and < 1.5 ln2
            hi = x - ln2_hi[sign];
            lo = ln2_lo[sign];
            k = 1 - sign - sign;
        } else {
            k = static_cast<int>(inv_ln2 * x + half[sign]);
            const double t = k;
            hi = x - t * ln2_hi[0];
            lo = t * ln2_lo[0];
        }
        x = hi - lo;
    } else if (hx < 0x3e300000u) {   // |x| < 2^-28
        return 1.0 + x;
    }
    const double t = x * x;
    const double c = x - t * (P1 + t * (P2 + t * (P3 + t * (P4 + t * P5))));
    if (k == 0) return 1.0 - ((x * c) / (c - 2.0) - x);
    const double y = 1.0 - ((lo - (x * c) / (2.0 - c)) - hi);
    return std::ldexp(y, k);
}

// e_log.c
double port_log(double x) {
    constexpr double ln2_hi = 6.93147180369123816490e-01, ln2_lo = 1.90821492927058770002e-10, two54 = 1.80143985094819840000e+16;
    constexpr double Lg1 = 6.666666666666735130e-01, Lg2 = 3.999999999940941908e-01, Lg3 = 2.857142874366239149e-01,
                     Lg4 = 2.222219843214978396e-01, Lg5 = 1.818357216161805012e-01, Lg6 = 1.531383769920937332e-01,
                     Lg7 = 1.479819860511658591e-01;
    int32_t hx = static_cast<int32_t>(high_word(x));
    const uint32_t lx = low_word(x);
    int k = 0;
    if (hx < 0x00100000) {   // x < 2^-1022
        if (((hx & 0x7fffffff) | static_cast<int32_t>(lx)) == 0) return -HUGE_VAL;
        if (hx < 0) return std::nan("");
        k -= 54;
        x *= two54;
        hx = static_cast<int32_t>(high_word(x));
    }
    if (hx >= 0x7ff00000) return x + x;
    k += (hx >> 20) - 1023;
    hx &= 0x000fffff;
    const int32_t i = (hx + 0x95f64) & 0x100000;
    x = with_high_word(x, static_cast<uint32_t>(hx | (i ^ 0x3ff00000)));   // x or x/2, in [sqrt(2)/2, sqrt(2))
    k += i >> 20;
    const double f = x - 1.0;
    const double dk = k;
    if ((0x000fffff & (2 + hx)) < 3) {   // -2^-20 <= f < 2^-20
        if (f == 0.0) return k == 0 ? 0.0 : dk * ln2_hi + dk * ln2_lo;
        const double R = f * f * (0.5 - 0.33333333333333333 * f);
        return k == 0 ? f - R : dk * ln2_hi - ((R - dk * ln2_lo) - f);
    }
    const double s = f / (2.0 + f);
    const double z = s * s;
    const double w = z * z;
    const double t1 = w * (Lg2 + w * (Lg4 + w * Lg6));
    const double t2 = z * (Lg1 + w * (Lg3 + w * (Lg5 + w * Lg7)));
    const double R = t2 + t1;
    if (((hx - 0x6147a) | (0x6b851 - hx)) > 0) {
        const double hfsq = 0.5 * f * f;
        return k == 0 ? f - (hfsq - s * (hfsq + R)) : dk * ln2_hi - ((hfsq - (s * (hfsq + R) + dk * ln2_lo)) - f);
    }
    return k == 0 ? f - s * (f - R) : dk * ln2_hi - ((s * (f - R) - dk * ln2_lo) - f);
}

// k_sin.c, k_cos.c: on [-pi/4, pi/4], x + y the reduced argument
double kernel_sin(double x, double y, bool tail) {
    constexpr double S1 = -1.66666666666666324348e-01, S2 = 8.33333333332248946124e-03, S3 = -1.98412698298579493134e-04,
                     S4 = 2.75573137070700676789e-06, S5 = -2.50507602534068634195e-08, S6 = 1.58969099521155010221e-10;
    const double z = x * x;
    const double w = z * z;
    const double r = S2 + z * (S3 + z * S4) + z * w * (S5 + z * S6);
    const double v = z * x;
    if (!tail) return x + v * (S1 + z * r);
    return x - ((z * (0.5 * y - v * r) - y) - v * S1);
}

double kernel_cos(double x, double y) {
    constexpr double C1 = 4.16666666666666019037e-02, C2 = -1.38888888888741095749e-03, C3 = 2.48015872894767294178e-05,
                     C4 = -2.75573143513906633035e-07, C5 = 2.08757232129817482790e-09, C6 = -1.13596475577881948265e-11;
    const double z = x * x;
    double w = z * z;
    const double r = z * (C1 + z * (C2 + z * C3)) + w * w * (C4 + z * (C5 + z * C6));
    const double hz = 0.5 * z;
    w = 1.0 - hz;
    return w + (((1.0 - w) - hz) + (z * r - x * y));
}

// e_rem_pio2.c, the medium-size path: x = n * pi/2 + (y0 + y1), for |x| < 2^20 * pi/2
int reduce_pio2(double x, double& y0, double& y1) {
    constexpr double inv_pio2 = 6.36619772367581382433e-01;
    constexpr double pio2_1 = 1.57079632673412561417e+00, pio2_1t = 6.07710050650619224932e-11;
    constexpr double pio2_2 = 6.07710050630396597660e-11, pio2_2t = 2.02226624879595063154e-21;
    constexpr double pio2_3 = 2.02226624871116645580e-21, pio2_3t = 8.47842766036889956997e-32;
    constexpr double to_int = 6755399441055744.0;   // 1.5 * 2^52: adding and subtracting it rounds to an integer
    const double fn = (x * inv_pio2 + to_int) - to_int;
    const int n = static_cast<int>(fn);
    double r = x - fn * pio2_1;
    double w = fn * pio2_1t;
    y0 = r - w;
    const int j = static_cast<int>((high_word(x) >> 20) & 0x7ff);
    if (j - static_cast<int>((high_word(y0) >> 20) & 0x7ff) > 16) {   // cancellation: a second step
        double t = r;
        w = fn * pio2_2;
        r = t - w;
        w = fn * pio2_2t - ((t - r) - w);
        y0 = r - w;
        if (j - static_cast<int>((high_word(y0) >> 20) & 0x7ff) > 49) {   // and a third
            t = r;
            w = fn * pio2_3;
            r = t - w;
            w = fn * pio2_3t - ((t - r) - w);
            y0 = r - w;
        }
    }
    y1 = (r - y0) - w;
    return n;
}

constexpr double REDUCE_LIMIT = 1647099.3291652855;   // 2^20 * pi/2

std::optional<double> port_sin_cos(double x, bool cosine, std::string& problem) {
    if (!std::isfinite(x)) return std::nan("");
    if (std::fabs(x) <= 0.78539816339744830962) {
        if (cosine) return kernel_cos(x, 0.0);
        return std::fabs(x) < 7.450580596923828e-09 ? x : kernel_sin(x, 0.0, false);
    }
    if (std::fabs(x) >= REDUCE_LIMIT) {
        problem = "is folded at compile time only for an argument below 1647099 (2^20 * pi/2) in magnitude";
        return std::nullopt;
    }
    double y0 = 0.0, y1 = 0.0;
    const int n = reduce_pio2(x, y0, y1) + (cosine ? 1 : 0);
    switch (n & 3) {
        case 0: return kernel_sin(y0, y1, true);
        case 1: return kernel_cos(y0, y1);
        case 2: return -kernel_sin(y0, y1, true);
        default: return -kernel_cos(y0, y1);
    }
}

// s_atan.c
double port_atan(double x) {
    constexpr double atan_hi[] = {4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01, 1.57079632679489655800e+00};
    constexpr double atan_lo[] = {2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17, 6.12323399573676603587e-17};
    constexpr double aT[] = {3.33333333333329318027e-01, -1.99999999998764832476e-01, 1.42857142725034663711e-01, -1.11111104054623557880e-01,
                             9.09088713343650656196e-02, -7.69187620504482999495e-02, 6.66107313738753120669e-02, -5.83357013379057348645e-02,
                             4.97687799461593236017e-02, -3.65315727442169155270e-02, 1.62858201153657823623e-02};
    const bool negative = (high_word(x) >> 31) != 0;
    const uint32_t ix = high_word(x) & 0x7fffffffu;
    if (ix >= 0x44100000u) {   // |x| >= 2^66
        if (std::isnan(x)) return x + x;
        return negative ? -(atan_hi[3] + atan_lo[3]) : atan_hi[3] + atan_lo[3];
    }
    int id = -1;
    if (ix < 0x3fdc0000u) {   // |x| < 0.4375
        if (ix < 0x3e400000u) return x;
    } else {
        x = std::fabs(x);
        if (ix < 0x3ff30000u) {   // |x| < 1.1875
            if (ix < 0x3fe60000u) {
                id = 0;
                x = (2.0 * x - 1.0) / (2.0 + x);
            } else {
                id = 1;
                x = (x - 1.0) / (x + 1.0);
            }
        } else if (ix < 0x40038000u) {   // |x| < 2.4375
            id = 2;
            x = (x - 1.5) / (1.0 + 1.5 * x);
        } else {
            id = 3;
            x = -1.0 / x;
        }
    }
    const double z = x * x;
    const double w = z * z;
    const double s1 = z * (aT[0] + w * (aT[2] + w * (aT[4] + w * (aT[6] + w * (aT[8] + w * aT[10])))));
    const double s2 = w * (aT[1] + w * (aT[3] + w * (aT[5] + w * (aT[7] + w * aT[9]))));
    if (id < 0) return x - x * (s1 + s2);
    const double result = atan_hi[id] - ((x * (s1 + s2) - atan_lo[id]) - x);
    return negative ? -result : result;
}

constexpr double PI = 3.14159265358979311600e+00;
constexpr double PI_LO = 1.2246467991473531772e-16;

double port_atan2(double y, double x) {
    if (std::isnan(x) || std::isnan(y)) return x + y;
    if (y == 0.0) {
        if (std::signbit(x)) return std::copysign(PI, y);
        return y;   // +-0
    }
    if (x == 0.0) return std::copysign(PI / 2, y);
    if (std::isinf(x)) {
        if (std::isinf(y)) return std::copysign(x > 0 ? PI / 4 : 3 * PI / 4, y);
        return x > 0 ? std::copysign(0.0, y) : std::copysign(PI, y);
    }
    if (std::isinf(y)) return std::copysign(PI / 2, y);
    const double z = port_atan(std::fabs(y / x));
    if (x > 0) return std::copysign(z, y);
    return std::copysign(PI - (z - PI_LO), y);
}

/// `x` = `m` * 2^`k` with `m` in [sqrt(2)/2, sqrt(2)): what `log2` and `log10` use, so a power of two gives an exact result.
double split_log(double x, int& k) {
    k = 0;
    double m = std::frexp(x, &k);   // [0.5, 1)
    if (m < 0.70710678118654752440) {
        m *= 2.0;
        --k;
    }
    return port_log(m);
}

std::optional<double> port_pow(double x, double y) {
    if (y == 0.0 || x == 1.0) return 1.0;
    if (std::isnan(x) || std::isnan(y)) return x + y;
    const bool integer_y = std::floor(y) == y;
    const bool odd_y = integer_y && std::fabs(y) < 9007199254740992.0 && std::fmod(y, 2.0) != 0.0;
    if (x < 0.0 && !integer_y && std::isfinite(x)) return std::nan("");
    if (std::isinf(y)) {
        if (x == -1.0) return 1.0;
        return (std::fabs(x) < 1.0) == (y < 0) ? HUGE_VAL : 0.0;
    }
    if (x == 0.0 || std::isinf(x)) {
        const bool large = (x == 0.0) == (y < 0);
        const double magnitude = large ? HUGE_VAL : 0.0;
        return odd_y && std::signbit(x) ? -magnitude : magnitude;
    }
    if (y == 0.5 && x > 0.0) return std::sqrt(x);   // exact, as the C library's is
    const double sign = x < 0.0 && odd_y ? -1.0 : 1.0;
    const double ax = std::fabs(x);
    if (integer_y && std::fabs(y) <= 1024.0) {   // by squaring: exact while the result fits (`pow(10.0, 5.0)` is 100000)
        auto n = static_cast<long long>(std::fabs(y));
        double base = ax, result = 1.0;
        while (n > 0) {
            if ((n & 1) != 0) result *= base;
            base *= base;
            n >>= 1;
        }
        return sign * (y < 0 ? 1.0 / result : result);
    }
    // exp(y * ln x), with ln x and the product kept as double-doubles (about 2^-100 apart from exact), so the result is as
    // close as exp makes it. ln x = k ln2 + ln m, m in [sqrt(2)/2, sqrt(2)); ln m = 2 atanh(s), s = (m - 1) / (m + 1).
    int k = 0;
    double m = std::frexp(ax, &k);
    if (m < 0.70710678118654752440) {
        m *= 2.0;
        --k;
    }
    const double f = m - 1.0;   // exact
    const double s = f / (2.0 + f);
    const double s_lo = std::fma(-s, 2.0 + f, f) / (2.0 + f);   // f / (2 + f) - s (2 + f is exact)
    const double z = s * s;
    double series = 0.0;   // 1/3 + z/5 + z^2/7 + ...: plenty of terms for z <= 0.0295
    for (int i = 12; i >= 1; --i) series = series * z + 1.0 / (2 * i + 1);
    const double tail = 2.0 * s * z * series;
    constexpr double ln2_hi = 6.93147180369123816490e-01, ln2_lo = 1.90821492927058770002e-10;   // ln2_hi has 32 bits: k * ln2_hi is exact
    const double a = k * ln2_hi;
    const double b = 2.0 * s;
    const double l_hi = a + b;
    const double l_lo = ((a - l_hi) + b) + (2.0 * s_lo + tail + k * ln2_lo);   // |a| >= |b| or a == 0: the rounding error of the sum
    const double ln_hi = l_hi + l_lo;
    const double ln_lo = l_lo - (ln_hi - l_hi);
    const double p = y * ln_hi;
    const double p_lo = std::fma(y, ln_hi, -p) + y * ln_lo;
    if (p > 709.79) return sign * HUGE_VAL;
    if (p < -745.2) return sign * 0.0;
    const double e = port_exp(p);
    return sign * (e + e * p_lo);
}

} // namespace

/// The value of the floating-point `@intrinsic` `name` ("llvm.sin", "libm.atan2") for `args`, computed in double; nothing
/// (and `problem` says why) when it cannot be folded.
std::optional<double> const_float_intrinsic(std::string_view name, const double* args, size_t count, std::string& problem) {
    const size_t dot = name.find('.');
    const std::string_view op = dot == std::string_view::npos ? name : name.substr(dot + 1);
    const double x = count > 0 ? args[0] : 0.0;
    const double y = count > 1 ? args[1] : 0.0;
    if (op == "sqrt") return std::sqrt(x);
    if (op == "fabs") return std::fabs(x);
    if (op == "floor") return std::floor(x);
    if (op == "ceil") return std::ceil(x);
    if (op == "trunc") return std::trunc(x);
    if (op == "round") return std::round(x);
    if (op == "roundeven") return std::nearbyint(x);   // the default rounding mode: to nearest, ties to even
    if (op == "copysign") return std::copysign(x, y);
    if (op == "minnum") return std::fmin(x, y);
    if (op == "maxnum") return std::fmax(x, y);
    if (op == "fma") return std::fma(x, y, count > 2 ? args[2] : 0.0);
    if (op == "exp") return port_exp(x);
    if (op == "exp2") {
        if (!std::isfinite(x)) return port_exp(x);
        if (x > 1024.0) return HUGE_VAL;
        if (x < -1080.0) return 0.0;
        const double k = std::nearbyint(x);
        return std::ldexp(port_exp((x - k) * 0.69314718055994530942), static_cast<int>(k));
    }
    if (op == "log") return port_log(x);
    if (op == "log2" || op == "log10") {
        if (!(x > 0.0) || !std::isfinite(x)) return port_log(x);
        int k = 0;
        const double m = split_log(x, k);
        if (op == "log2") return k + m * 1.44269504088896340736;
        const double result = k * 3.01029995663611771306e-01 + (k * 3.69423907715893078616e-13 + m * 4.34294481903251816668e-01);
        const double whole = std::nearbyint(result);   // a power of ten gives its exponent exactly
        if (whole == result || std::fabs(whole) > 22.0 || std::fabs(whole - result) > 1e-12) return result;
        double power = 1.0;
        for (int i = 0; i < static_cast<int>(std::fabs(whole)); ++i) power *= 10.0;
        return (whole >= 0 ? power : 1.0 / power) == x ? whole : result;
    }
    if (op == "pow") return port_pow(x, y);
    if (op == "sin") return port_sin_cos(x, false, problem);
    if (op == "cos") return port_sin_cos(x, true, problem);
    if (op == "tan") {
        const auto s = port_sin_cos(x, false, problem);
        const auto c = s ? port_sin_cos(x, true, problem) : std::nullopt;
        if (!c) return std::nullopt;
        return *s / *c;
    }
    if (op == "atan") return port_atan(x);
    if (op == "atan2") return port_atan2(x, y);
    if (op == "asin") {
        if (std::fabs(x) > 1.0) return std::nan("");
        return port_atan2(x, std::sqrt((1.0 - x) * (1.0 + x)));
    }
    if (op == "acos") {
        if (std::fabs(x) > 1.0) return std::nan("");
        return port_atan2(std::sqrt((1.0 - x) * (1.0 + x)), x);
    }
    if (op == "sinh" || op == "cosh" || op == "tanh") {
        if (std::isnan(x)) return x;
        const double ax = std::fabs(x);
        if (op == "tanh") {
            if (ax > 22.0) return std::copysign(1.0, x);
            if (ax < 1e-8) return x;
            const double t = port_exp(2.0 * ax);
            return std::copysign((t - 1.0) / (t + 1.0), x);
        }
        if (op == "sinh" && ax < 1e-8) return x;
        if (ax > 710.5) return op == "cosh" ? HUGE_VAL : std::copysign(HUGE_VAL, x);
        const double e = ax > 709.0 ? port_exp(ax - 0.69314718055994530942) : port_exp(ax) * 0.5;   // e^|x| / 2, without overflow
        const double inverse = ax > 709.0 ? 0.0 : 0.25 / e;
        return op == "cosh" ? e + inverse : std::copysign(e - inverse, x);
    }
    if (op == "cbrt") {
        if (x == 0.0 || !std::isfinite(x)) return x;
        double r = std::copysign(port_exp(port_log(std::fabs(x)) / 3.0), x);
        for (int i = 0; i < 2; ++i) r = r - (r * r * r - x) / (3.0 * r * r);   // Newton: the cube root to the last bit or so
        const double whole = std::nearbyint(r);
        return whole * whole * whole == x ? whole : r;
    }
    if (op == "hypot") {
        const double a = std::fmax(std::fabs(x), std::fabs(y));
        const double b = std::fmin(std::fabs(x), std::fabs(y));
        if (std::isinf(x) || std::isinf(y)) return HUGE_VAL;
        if (std::isnan(a) || std::isnan(b)) return std::nan("");
        if (a == 0.0) return 0.0;
        const double r = b / a;
        return a * std::sqrt(1.0 + r * r);
    }
    problem = "has no compile-time form ('" + std::string(name) + "')";
    return std::nullopt;
}

} // namespace fool
