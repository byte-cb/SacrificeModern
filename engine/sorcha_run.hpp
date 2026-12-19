#pragma once
#include "sacrifice/saxs.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace sacrifice {
// A visual-only cycle for Sorcha's 32-bone replacement. Phase follows the posed
// frame (including reverse playback), keeping the stock timing and foot order.
inline SaxsPose sorcha_run(const SaxsModel& model, float phase) {
    constexpr float pi = std::numbers::pi_v<float>;
    constexpr float rad = pi / 180;
    const float a = phase * 2 * pi;
    const float swing = std::sin(a), lift = -std::cos(2 * a);
    const float height = .976f + .023f * lift;
    SaxsAnimation animation;
    animation.bones = 32;
    auto& frame = animation.frames.emplace_back();
    frame.rotations.resize(32, {0, 0, 0, 1});
    // Author local rotations in export space (X pitch, Y yaw, Z roll).
    // SXCore stores the conjugate, with the X axis reflected.
    auto rotate = [&](int i, float x, float y = 0, float z = 0) {
        const float cx = std::cos(x / 2), sx = std::sin(x / 2);
        const float cy = std::cos(y / 2), sy = std::sin(y / 2);
        const float cz = std::cos(z / 2), sz = std::sin(z / 2);
        frame.rotations[i] = {-(sx * cy * cz + cx * sy * sz), cx * sy * cz - sx * cy * sz,
                              cx * cy * sz + sx * sy * cz, cx * cy * cz - sx * sy * sz};
    };
    for (int side : {-1, 1}) {
        const int hip = side > 0 ? 5 : 2;
        const float t = phase + (side < 0 ? .5f : 0.f);
        // Ankle targets relative to the hip. The foot travels back at constant
        // speed during support, folds behind the knee, then reaches forward.
        struct Key {
            float back, up, pitch;
        };
        static constexpr Key stride[] = {{0, 0, 0},          {.18f, 0, 0},        {.35f, .022f, -7},
                                         {.46f, .123f, -29}, {.46f, .244f, -47},  {.32f, .292f, -53},
                                         {.10f, .26f, -40},  {-.15f, .185f, -21}, {-.34f, .115f, -5},
                                         {-.42f, .063f, 6},  {-.36f, .012f, 4},   {-.18f, 0, 0}};
        const float key = (t - std::floor(t)) * 12;
        const int i = static_cast<int>(key) % 12;
        auto sample = [&](float Key::* field) {
            const float p = stride[(i + 11) % 12].*field, q = stride[i].*field;
            const float r = stride[(i + 1) % 12].*field, s = stride[(i + 2) % 12].*field;
            const float u = key - std::floor(key);
            return q + .5f * u * (r - p + u * (2 * p - 5 * q + 4 * r - s + u * (3 * (q - r) + s - p)));
        };
        // Solve in the sagittal plane, accounting for the bent bind pose.
        const auto& thigh = model.bones[hip + 1].offset;
        const auto& shin = model.bones[hip + 2].offset;
        const float l = std::hypot(thigh[1], thigh[2]), m = std::hypot(shin[1], shin[2]);
        const float back = sample(&Key::back);
        const float down = height + model.bones[hip].offset[1] - .215f - std::max(0.f, sample(&Key::up));
        const float distance = std::min(std::hypot(back, down), l + m - .002f);
        const float bend =
            std::acos(std::clamp((distance * distance - l * l - m * m) / (2 * l * m), -1.f, 1.f));
        const float upper = std::atan2(-back, down) + std::atan2(m * std::sin(bend), l + m * std::cos(bend));
        const float hip_angle = upper + std::atan2(thigh[2], -thigh[1]);
        const float shin_angle = upper - bend + std::atan2(shin[2], -shin[1]);
        rotate(hip, hip_angle, 0, -side * .061f);
        rotate(hip + 1, shin_angle - hip_angle);
        rotate(hip + 2, sample(&Key::pitch) * rad - shin_angle, 0, side * .061f);

        const int arm = side > 0 ? 24 : 21;
        const float drive = side * std::sin(a + .1f);
        rotate(arm, (-5 + 29 * drive) * rad, 0, -side * 24 * rad);
        rotate(arm + 1, (65 + 6 * drive) * rad, -side * 12 * rad, -side * 24 * rad);
        // Turn the palms inward around each forearm axis, keeping the doll upright.
        const auto& wrist = model.bones[arm + 2].offset;
        const float twist = -side * (side > 0 ? 66.f : 81.f) * rad / 2;
        const float scale = std::sin(twist) / std::hypot(wrist[0], wrist[1], wrist[2]);
        frame.rotations[arm + 2] = {wrist[0] * scale, wrist[1] * scale, wrist[2] * scale, std::cos(twist)};
    }
    rotate(8, -7 * rad, 0, 2 * rad * std::cos(a));
    rotate(9, -5 * rad, 7 * rad * swing);
    rotate(12, -6 * rad, -3 * rad * swing);
    rotate(13, -18 * rad, -4 * rad * swing, -2 * rad * std::cos(a));
    // Let the locks and doll lag the stride while the gaze stays level.
    rotate(14, (12 + 3 * std::sin(2 * a - .4f)) * rad, 0, 4 * rad * std::sin(a - .35f));
    rotate(15, 5 * rad * std::sin(2 * a - .9f));
    rotate(16, (-12 + 8 * std::sin(2 * a - 1.6f)) * rad);
    for (int lock : {17, 19}) {
        rotate(lock, (-8 + 5 * std::sin(2 * a - .8f)) * rad);
        rotate(lock + 1, 7 * rad * std::sin(2 * a - 1.6f));
    }
    rotate(27, .15f * std::sin(a - .4f));
    rotate(28, -.09f * std::sin(a - .4f));
    auto pose = saxs_pose(model, animation, 0);
    pose.root = model.bones.front().offset;
    pose.root[0] -= .021f * std::cos(a);
    pose.root[1] = height;
    return pose;
}
} // namespace sacrifice
