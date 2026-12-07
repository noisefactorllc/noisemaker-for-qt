#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace nm::hash {

inline uint32_t hashU32(uint32_t u) {
    const uint32_t state = u * 747796405u + 2891336453u;
    const uint32_t shift = (state >> 28u) + 4u;
    const uint32_t word = ((state >> shift) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

inline uint32_t hashUvec2(uint32_t x, uint32_t y) {
    return hashU32(x ^ hashU32(y));
}

inline uint32_t hashUvec3(uint32_t x, uint32_t y, uint32_t z) {
    return hashU32(x ^ hashU32(y ^ hashU32(z)));
}

inline uint32_t hashUvec4(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    return hashU32(x ^ hashU32(y ^ hashU32(z ^ hashU32(w))));
}

inline std::array<uint32_t, 3> pcg3d(uint32_t x, uint32_t y, uint32_t z) {
    x = x * 1664525u + 1013904223u;
    y = y * 1664525u + 1013904223u;
    z = z * 1664525u + 1013904223u;
    x += y * z;
    y += z * x;
    z += x * y;
    x ^= x >> 16u;
    y ^= y >> 16u;
    z ^= z >> 16u;
    x += y * z;
    y += z * x;
    z += x * y;
    return {x, y, z};
}

inline float hashToUnorm(uint32_t h) {
    return static_cast<float>(h >> 8u) * (1.0f / 16777216.0f);
}

inline uint32_t seedU32(int32_t seed) {
    return static_cast<uint32_t>(seed);
}

inline uint32_t randU32(uint32_t seed, uint32_t index) {
    return hashUvec2(seed, index);
}

inline float randF32(uint32_t seed, uint32_t index) {
    return hashToUnorm(randU32(seed, index));
}

inline int32_t latticeI32(float x) {
    return static_cast<int32_t>(std::floor(x));
}

inline std::array<int32_t, 2> latticeIvec2(float x, float y) {
    return {latticeI32(x), latticeI32(y)};
}

inline std::array<int32_t, 3> latticeIvec3(float x, float y, float z) {
    return {latticeI32(x), latticeI32(y), latticeI32(z)};
}

inline uint32_t cellHash2(int32_t cx, int32_t cy, uint32_t seed) {
    return hashUvec3(static_cast<uint32_t>(cx), static_cast<uint32_t>(cy), seed);
}

inline uint32_t cellHash3(int32_t cx, int32_t cy, int32_t cz, uint32_t seed) {
    return hashUvec4(static_cast<uint32_t>(cx), static_cast<uint32_t>(cy), static_cast<uint32_t>(cz), seed);
}

} // namespace nm::hash
