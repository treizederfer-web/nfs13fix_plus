#include "steering_response.h"

#include <cmath>
#include <cstdio>
#include <initializer_list>

namespace {

int failures = 0;

void Check(bool condition, const char* message)
{
    if (!condition) {
        std::printf("FAIL: %s\n", message);
        ++failures;
    }
}

bool Near(float a, float b, float tolerance = 0.002f)
{
    return std::fabs(a - b) <= tolerance;
}

float Simulate(int fps, float seconds)
{
    steering::response::Filter filter;
    const int frames = static_cast<int>(std::round(static_cast<float>(fps) * seconds));
    const float dt = 1.0f / static_cast<float>(fps);
    float value = 0.0f;
    for (int i = 0; i < frames; ++i)
        value = filter.Update(0.8f, 52, 32, dt);
    return value;
}

} // namespace

int main()
{
    using steering::response::Filter;
    using steering::response::ShapeInput;

    Check(Near(ShapeInput(0.0f, 52), 0.0f), "zero input remains zero");
    Check(Near(ShapeInput(1.0f, 52), 1.0f), "positive full lock is preserved");
    Check(Near(ShapeInput(-1.0f, 52), -1.0f), "negative full lock is preserved");
    Check(Near(ShapeInput(-0.2f, 52), -ShapeInput(0.2f, 52)),
          "response curve is symmetric");
    Check(ShapeInput(0.2f, 52) > 0.2f, "52 gives a small positive centre-response boost");
    Check(ShapeInput(0.2f, 25) < 0.2f, "values below 50 soften response");
    Check(ShapeInput(0.2f, 5) < ShapeInput(0.2f, 25),
          "lower values soften progressively");
    Check(ShapeInput(0.5f, 5) < 0.20f,
          "minimum linearity strongly softens half-stick input");
    Check(ShapeInput(0.25f, 5) < 0.05f,
          "minimum linearity heavily softens small partial input");

    for (const int linearity : {5, 25, 50, 52, 99}) {
        float previous = 0.0f;
        for (int i = 0; i <= 100; ++i) {
            const float input = static_cast<float>(i) / 100.0f;
            const float output = ShapeInput(input, linearity);
            Check(output >= previous, "response curve is monotonic");
            previous = output;
        }
    }

    Filter filter;
    const float dt = 1.0f / 60.0f;
    const float first = filter.Update(0.8f, 52, 32, dt);
    Check(first > 0.0f && first < ShapeInput(0.8f, 52),
          "first steering update ramps instead of jumping to target");

    float current = first;
    bool monotonic = true;
    for (int i = 0; i < 12; ++i) {
        const float next = filter.Update(0.8f, 52, 32, dt);
        monotonic = monotonic && next >= current && next <= ShapeInput(0.8f, 52);
        current = next;
    }
    Check(monotonic, "filter approaches a steady target without overshoot");
    Check(current > 0.79f, "filter reaches the target promptly");

    const float beforeReverse = current;
    const float reverse = filter.Update(-0.8f, 52, 32, dt);
    Check(reverse < beforeReverse && reverse > -ShapeInput(0.8f, 52),
          "direction reversal is progressive and does not jump to opposite lock");

    const float at60 = Simulate(60, 0.10f);
    const float at144 = Simulate(144, 0.10f);
    Check(std::fabs(at60 - at144) < 0.03f,
          "response remains consistent at 60 and 144 FPS");

    Filter afterPause;
    float beforePause = 0.0f;
    for (int i = 0; i < 8; ++i)
        beforePause = afterPause.Update(0.8f, 5, 180, dt);
    const float resumed = afterPause.Update(0.8f, 5, 180, 0.5f);
    Check(resumed > beforePause,
          "long pause preserves filter state and continues toward the target");
    Check(resumed < ShapeInput(0.8f, 5),
          "long pause is capped to one frame and cannot cause a steering jump");

    if (failures != 0) {
        std::printf("%d steering response test(s) failed.\n", failures);
        return 1;
    }

    std::printf("All steering response tests passed.\n");
    return 0;
}
