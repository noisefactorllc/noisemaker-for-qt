#pragma once

// draws.h -- seeded draws, port of the REFERENCE shaders/src/lang/draws.js.
//
// A draw is a function of a uint32 seed and a string key. Every hash and draw
// uses 32-bit unsigned arithmetic so that every implementation reproduces the
// same values (draws.js: "the mappings below fix every remaining float
// operation, so that every implementation reproduces the same values").
// The validator uses these to give an unauthored `seed` parameter, and any
// parameter with `inheritsSeed: true`, the value it inherits from the
// program (or element) seed.

#include "js_number.h"

#include <QJsonArray>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

namespace nm::draws {

inline constexpr double kTwo32 = 4294967296.0;
inline constexpr double kTwo24 = 16777216.0;
inline constexpr double kInt32Min = -2147483648.0;
inline constexpr double kInt32Max = 2147483647.0;

inline const QString kPinKey = QStringLiteral("pin");

inline uint32_t mix32(uint32_t x) {
    uint32_t z = x + 0x9E3779B9u;
    z = (z ^ (z >> 16u)) * 0x21F0AAADu;
    z = (z ^ (z >> 15u)) * 0x735A2D97u;
    return z ^ (z >> 15u);
}

// FNV-1a, 32 bits, over the UTF-8 bytes of `text`.
inline uint32_t fnv1a32(const std::string& text) {
    uint32_t h = 0x811C9DC5u;
    for (const unsigned char byte : text) {
        h = (h ^ byte) * 0x01000193u;
    }
    return h;
}

// The draw for a seed and a key: mix32(mix32(seed) ^ fnv1a32(key)).
inline uint32_t drawU32(uint32_t seed, const QString& key) {
    return mix32(mix32(seed) ^ fnv1a32(key.toStdString()));
}

inline void assertInt32Bound(double value, const char* what) {
    if (!std::isfinite(value) || std::floor(value) != value) {
        throw std::out_of_range(
            QStringLiteral("randInt(min, max) requires whole-number bounds, got %1 %2")
                .arg(QString::fromLatin1(what), js::numberToString(value))
                .toStdString());
    }
    if (value < kInt32Min || value > kInt32Max) {
        throw std::out_of_range(
            QStringLiteral("randInt(min, max) bounds must be from -2147483648 to 2147483647, got %1 %2")
                .arg(QString::fromLatin1(what), js::numberToString(value))
                .toStdString());
    }
}

// randIntFrom(u, min, max): an integer from min to max, inclusive. Swapped
// bounds are put in order. The range is exact in f64, so a range of 2^32
// does not wrap.
inline double randIntFrom(uint32_t u, double min, double max) {
    assertInt32Bound(min, "min");
    assertInt32Bound(max, "max");
    if (max < min) {
        const double t = min;
        min = max;
        max = t;
    }
    const int64_t minI = static_cast<int64_t>(min);
    const int64_t maxI = static_cast<int64_t>(max);
    const uint64_t span = static_cast<uint64_t>(maxI - minI) + 1ULL;
    return min + static_cast<double>(static_cast<uint64_t>(u) % span);
}

// randFrom(u, min, max): the top 24 bits of the draw as a fraction, then three
// separate f64 operations. Reversed bounds are not swapped. FP contraction is
// disabled so arm64 Release builds never fuse `min + f * d` into fmadd.
inline double randFrom(uint32_t u, double min = 0.0, double max = 1.0) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
    if (!std::isfinite(min) || !std::isfinite(max)) {
        throw std::out_of_range("rand(min, max) requires numeric arguments");
    }
    const double f = static_cast<double>(u >> 8u) / kTwo24;
    const double d = max - min;
    if (!std::isfinite(d)) {
        return min * (1.0 - f) + max * f;
    }
    const double m = f * d;
    return min + m;
}

// pick: the index of the chosen item.
inline int pickIndex(uint32_t u, int length) {
    if (length < 1) {
        throw std::out_of_range("pick needs at least one value");
    }
    return static_cast<int>(u % static_cast<uint32_t>(length));
}

// chance(p) and maybe(p): threshold floor(p * 2^32) compared as f64.
inline bool chanceFrom(uint32_t u, double p, const char* what = "chance(p)") {
    if (std::isnan(p)) {
        throw std::out_of_range(
            QStringLiteral("%1 requires a numeric probability").arg(QString::fromLatin1(what)).toStdString());
    }
    if (p < 0.0 || p > 1.0) {
        throw std::out_of_range(
            QStringLiteral("%1: the probability must be between 0 and 1").arg(QString::fromLatin1(what)).toStdString());
    }
    return static_cast<double>(u) < std::floor(p * kTwo32);
}

// The draw of one randColor component, derived from the call's one draw.
inline uint32_t colorComponentDraw(uint32_t u, const QString& name) {
    return mix32(u ^ fnv1a32(name.toStdString()));
}

// randColor(h:, s:, v:): returns quantized [r/255, g/255, b/255, 1] matching
// hexToColor(randColorFrom(u, given)) in shaders/src/lang/randomize.js.
inline QJsonArray randColorRgbaFrom(uint32_t u,
                                    std::optional<double> hOpt = std::nullopt,
                                    std::optional<double> sOpt = std::nullopt,
                                    std::optional<double> vOpt = std::nullopt) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
    const double h = hOpt.has_value() ? *hOpt : randFrom(colorComponentDraw(u, QStringLiteral("h")));
    const double s = sOpt.has_value() ? *sOpt : randFrom(colorComponentDraw(u, QStringLiteral("s")));
    const double v = vOpt.has_value() ? *vOpt : randFrom(colorComponentDraw(u, QStringLiteral("v")));
    if (!std::isfinite(h)) {
        throw std::out_of_range("randColor(): h must be a number");
    }
    if (!std::isfinite(s) || s < 0.0 || s > 1.0) {
        throw std::out_of_range("randColor(): s must be between 0 and 1");
    }
    if (!std::isfinite(v) || v < 0.0 || v > 1.0) {
        throw std::out_of_range("randColor(): v must be between 0 and 1");
    }
    const double hw = h - std::floor(h);
    auto channel = [&](int n) -> double {
        double k = static_cast<double>(n) + 6.0 * hw;
        if (k >= 6.0) k -= 6.0;
        const double m = std::max(0.0, std::min({k, 4.0 - k, 1.0}));
        const double vs = v * s;
        const double c = v - vs * m;
        const int byte = std::min(255, std::max(0, static_cast<int>(std::floor(255.0 * c + 0.5))));
        return static_cast<double>(byte) / 255.0;
    };
    QJsonArray rgba;
    rgba.append(channel(5));
    rgba.append(channel(3));
    rgba.append(channel(1));
    rgba.append(1.0);
    return rgba;
}

namespace pathSegment {
inline QString named(const QString& name) { return QStringLiteral("k:") + name; }
inline QString arg(int index) { return QStringLiteral("a%1").arg(index); }
inline QString component(int index) { return QStringLiteral("c%1").arg(index); }
inline QString operand(int index) { return QStringLiteral("o%1").arg(index); }
} // namespace pathSegment

inline QString joinKey(const QStringList& segments) {
    QStringList nonEmpty;
    for (const QString& s : segments) {
        if (!s.isEmpty()) nonEmpty.append(s);
    }
    return nonEmpty.join(QLatin1Char('/'));
}

} // namespace nm::draws
