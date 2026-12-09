// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Pure checks (no game): the sphere test the light-linking copy uses (same float order as the game's, boundary cases
// flagged as uncertain), and light detail's math (screen size, fade band, the LOD call's frustum test).
#include "LightMath.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
enum class Outcome { Inside, Outside, Uncertain };
Outcome Test(float lx, float ly, float lz, float lr, float cx, float cy, float cz, float cr) {
    const float dy = ly - cy, dx = lx - cx, dz = lz - cz;
    const float reach = std::sqrt(dy * dy + dx * dx + dz * dz) - cr;
    if (std::fabs(lr - reach) <= 1.0e-3f * std::fmax(1.0f, std::fabs(lr))) return Outcome::Uncertain;
    return lr <= reach ? Outcome::Outside : Outcome::Inside;
}
int failures = 0;
void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    Expect(Test(0, 0, 0, 100, 50, 0, 0, 10) == Outcome::Inside, "overlap is inside");
    Expect(Test(0, 0, 0, 100, 500, 0, 0, 10) == Outcome::Outside, "far is outside");
    Expect(Test(0, 0, 0, 100, 110, 0, 0, 10) == Outcome::Uncertain, "touching is uncertain");
    Expect(Test(0, 0, 0, 100, 110.05f, 0, 0, 10) == Outcome::Uncertain, "within the margin is uncertain");
    Expect(Test(0, 0, 0, 100, 111, 0, 0, 10) == Outcome::Outside, "past the margin is outside");
    Expect(Test(0, 0, 0, 0, 0, 0, 0, 0) == Outcome::Uncertain, "zero radius at the centre is uncertain");
    // Light detail: screen size. A 100-unit light 1000 units away, 600 pixels per unit of tangent: 600 * 100 / sqrt(1e6 - 1e4).
    namespace lm = fl::lightmath;
    const float px = lm::ScreenPixels(1000.0f, 0.0f, 0.0f, 100.0f, 600.0f);
    Expect(std::fabs(px - 600.0f * 100.0f / std::sqrt(990000.0f)) < 1e-3f, "screen size from distance");
    Expect(lm::ScreenPixels(50.0f, 0.0f, 0.0f, 100.0f, 600.0f) < 0.0f, "camera inside the light: no size");
    Expect(lm::ScreenPixels(1000.0f, 0.0f, 0.0f, 100.0f, 0.0f) < 0.0f, "no screen scale: no size");
    Expect(lm::ScreenPixels(0.0f, 1000.0f, 0.0f, 100.0f, 600.0f) == px, "size does not depend on direction");
    // Fade band.
    Expect(lm::FadeDimmer(20.0f, 8.0f, 16.0f, 1.0f / 4096) == 1.0f, "above the band: full");
    Expect(std::fabs(lm::FadeDimmer(12.0f, 8.0f, 16.0f, 1.0f / 4096) - 0.5f) < 1e-6f, "middle of the band: half");
    Expect(lm::FadeDimmer(4.0f, 8.0f, 16.0f, 1.0f / 4096) == 1.0f / 4096, "below the band: the floor, never zero");
    Expect(lm::FadeDimmer(4.0f, 16.0f, 8.0f, 1.0f / 4096) == 1.0f, "no band: full");
    // The LOD call's frustum test: one active plane x >= 0 (normal +x, constant 0) at +0x3C, mask bit 0 at +0x9C.
    std::array<std::uint8_t, 0xA0> culler{};
    const float plane[4]{1.0f, 0.0f, 0.0f, 0.0f};
    std::memcpy(culler.data() + 0x3C, plane, sizeof(plane));
    const std::uint32_t mask = 1;
    std::memcpy(culler.data() + 0x9C, &mask, sizeof(mask));
    Expect(!lm::OutsideFrustum(culler.data(), 50.0f, 0.0f, 0.0f, 10.0f), "in front of the plane: inside");
    Expect(!lm::OutsideFrustum(culler.data(), -5.0f, 0.0f, 0.0f, 10.0f), "straddling the plane: inside");
    Expect(lm::OutsideFrustum(culler.data(), -50.0f, 0.0f, 0.0f, 10.0f), "wholly behind the plane: outside");
    Expect(lm::OutsideFrustum(culler.data(), -10.0f, 0.0f, 0.0f, 10.0f), "touching from behind: outside (the game's <=)");
    const std::uint32_t none = 0;
    std::memcpy(culler.data() + 0x9C, &none, sizeof(none));
    Expect(!lm::OutsideFrustum(culler.data(), -50.0f, 0.0f, 0.0f, 10.0f), "inactive plane: ignored");
    Expect(!lm::OutsideFrustum(nullptr, -50.0f, 0.0f, 0.0f, 10.0f), "no culler: never outside");
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
