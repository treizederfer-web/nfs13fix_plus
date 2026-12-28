#pragma once

#include <algorithm>
#include <cmath>

namespace steering::response {

// A small, monotonic response-curve adjustment around the neutral setting.
// 50 is linear; values above 50 add a little centre response, values below
// 50 soften it. The curve always preserves zero and full lock.
inline float ShapeInput(float input, int linearity) noexcept
{
    if (!std::isfinite(input))
        return 0.0f;

    const float sign = std::signbit(input) ? -1.0f : 1.0f;
    const float value = std::clamp(std::fabs(input), 0.0f, 1.0f);
    const int level = std::clamp(linearity, 1, 99);

    // Use a power curve rather than the previous shallow quadratic adjustment.
    // At the minimum setting (5), partial stick movement is strongly softened
    // while zero and full lock remain exact. Values above 50 add centre response.
    const float exponent = level < 50
        ? 1.0f + (50.0f - static_cast<float>(level)) * (1.4f / 45.0f)
        : 1.0f - (static_cast<float>(level) - 50.0f) * (0.45f / 49.0f);

    const float shaped = std::pow(value, exponent);
    return sign * std::clamp(shaped, 0.0f, 1.0f);
}

// First-order, time-based response filter. Smoothing is expressed in
// milliseconds and is independent of the game's frame rate.
class Filter {
public:
    void Reset() noexcept
    {
        value_ = 0.0f;
        initialized_ = false;
    }

    float Update(float input, int linearity, int smoothingMs, float deltaSeconds) noexcept
    {
        const float target = ShapeInput(input, linearity);

        if (!initialized_) {
            value_ = 0.0f;
            initialized_ = true;
        }

        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            deltaSeconds = 0.0f;

        // A long pause (loading, crash transition, focus loss) must not reset
        // the steering filter. Resetting here made QuickSteer appear to switch
        // off and back on after collisions or other long frame stalls. Preserve
        // the last output and advance by one normal frame instead.
        if (deltaSeconds > 0.10f)
            deltaSeconds = 1.0f / 60.0f;

        const float tau = static_cast<float>(std::clamp(smoothingMs, 10, 300)) * 0.001f;
        const float alpha = deltaSeconds > 0.0f
            ? 1.0f - std::exp(-deltaSeconds / tau)
            : 0.0f;

        value_ += (target - value_) * alpha;
        value_ = std::clamp(value_, -1.0f, 1.0f);
        return value_;
    }

private:
    float value_ = 0.0f;
    bool initialized_ = false;
};

} // namespace steering::response
