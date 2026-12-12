#pragma once

#include <QJsonValue>
#include <QString>

#include <cmath>
#include <optional>

namespace nm::discrete {

// Exact IEEE-754 binary64 discrete integer rounding and range admission.
// Rejects non-finite values and |round(x)| >= 2^24, rounds by ECMAScript
// Math.round before clamping, and canonicalizes discrete zero to +0.0.
constexpr double kDiscreteIntLimit = 16777216.0; // 2^24
constexpr double kTwoPow52 = 4503599627370496.0; // 2^52

inline double jsMathRound(double x) {
    if (!std::isfinite(x)) return x;
    if (x == 0.0) return 0.0;
    if (std::abs(x) >= kTwoPow52) return x;
    const double whole = std::floor(x);
    const double rounded = (x - whole >= 0.5) ? (whole + 1.0) : whole;
    return rounded == 0.0 ? 0.0 : rounded;
}

struct CoerceResult {
    bool ok = false;
    double value = 0.0;
    double rounded = 0.0;
    bool outOfRange = false;
    QString error;
};

inline CoerceResult coerce(double x,
                           const QJsonValue& minVal = QJsonValue(QJsonValue::Undefined),
                           const QJsonValue& maxVal = QJsonValue(QJsonValue::Undefined),
                           bool clamp = true,
                           bool validateClampedResult = false) {
    CoerceResult res;
    if (!std::isfinite(x)) {
        res.error = QStringLiteral("value must be finite");
        return res;
    }
    const double rounded = jsMathRound(x);
    if (!validateClampedResult && (std::abs(x) >= kDiscreteIntLimit || std::abs(rounded) >= kDiscreteIntLimit)) {
        res.error = QStringLiteral("integer magnitude must be below 2^24 (16777216)");
        return res;
    }
    double out = rounded;
    if (clamp) {
        if (minVal.isDouble() && out < minVal.toDouble()) out = minVal.toDouble();
        if (maxVal.isDouble() && out > maxVal.toDouble()) out = maxVal.toDouble();
    }
    if (std::abs(out) >= kDiscreteIntLimit) {
        res.error = QStringLiteral("integer magnitude must be below 2^24 (16777216)");
        return res;
    }
    if (out == 0.0) out = 0.0;
    res.ok = true;
    res.rounded = rounded;
    res.value = out;
    res.outOfRange = (out != rounded);
    return res;
}

} // namespace nm::discrete
