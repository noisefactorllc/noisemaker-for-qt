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

#include <QString>

#include <cmath>
#include <cstdint>
#include <string>

namespace nm::draws {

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

// randIntFrom(u, min, max): an integer from min to max, inclusive. Swapped
// bounds are put in order. The range is exact in f64, so a range of 2^32
// does not wrap.
inline double randIntFrom(uint32_t u, double min, double max) {
    if (max < min) {
        const double t = min;
        min = max;
        max = t;
    }
    const double range = max - min + 1.0;
    const uint64_t span = static_cast<uint64_t>(range);
    return min + static_cast<double>(static_cast<uint64_t>(u) % span);
}

} // namespace nm::draws
