#pragma once
// The fast VU interpreter's add, subtract and multiply, cut toward zero as the console cuts them, to the same bits as the compiled VU1
// programs, whose body runs with the rounding control of MXCSR set that way (ps2/vu_ops.hpp, "The rounding"; issue #128).
// Worked out from the PC's own result rounded to nearest, so the rounding mode of the thread does not matter. A sum: its exact error (the
// two-sum of Knuth) tells whether it was rounded away from zero, and then it steps one unit back. A product of two floats is exact as a
// double; cut to float the same way. An infinite sum (an overflow) is left to the caller's clean-up, which makes it the largest float, as
// cutting would; an infinite product becomes the largest float here. Checked without a game by tests/test_vu_round.cpp.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace ps2::vucut {

inline float step_in(float r) {
    std::uint32_t x;
    std::memcpy(&x, &r, 4);
    --x;
    std::memcpy(&r, &x, 4);
    return r;
}

inline float add_cut(float a, float b) {
    const float s = a + b;
    if (!std::isfinite(s) || s == 0.0f) return s;
    const float bb = s - a;
    const float err = (a - (s - bb)) + (b - bb);
    // Next to the largest float `bb` can become infinite, but only when s was rounded away from zero by exactly half a unit. err is then no number,
    // both comparisons are false, and the step is right.
    return (s > 0.0f ? err >= 0.0f : err <= 0.0f) ? s : step_in(s);
}

inline float sub_cut(float a, float b) { return add_cut(a, -b); }

inline float mul_cut(float a, float b) {
    const double d = static_cast<double>(a) * static_cast<double>(b);
    const float p = static_cast<float>(d);
    if (!std::isfinite(p) || p == 0.0f)
        return std::isfinite(p) ? p : (d > 0 ? std::numeric_limits<float>::max() : -std::numeric_limits<float>::max());
    return std::fabs(static_cast<double>(p)) > std::fabs(d) ? step_in(p) : p;
}

}  // namespace ps2::vucut
