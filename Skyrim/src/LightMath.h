// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
// Light detail's pure math (no game types), shared by the plugin and its tests.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace fl::lightmath {
// A light's height on screen in pixels from its distance only (camera to centre d, radius r, pixels per unit of tangent):
// r over the tangent length sqrt(d^2 - r^2). Negative when the camera is inside or at the sphere.
inline float ScreenPixels(float dx, float dy, float dz, float radius, float pixelsPerTangent) noexcept {
    if (pixelsPerTangent <= 0.0f) return -1.0f;
    const float t2 = dx * dx + dy * dy + dz * dz - radius * radius;
    return t2 > 1.0f ? pixelsPerTangent * radius / std::sqrt(t2) : -1.0f;
}

// The fade band's dimmer: 1 at or above fadePixels, down to `floor` at minPixels and below.
inline float FadeDimmer(float pixels, float minPixels, float fadePixels, float floor) noexcept {
    if (fadePixels <= minPixels) return 1.0f;
    return std::clamp((pixels - minPixels) / (fadePixels - minPixels), floor, 1.0f);
}

// The light LOD call's frustum test on its culling process: six planes from +0x3C, 16 bytes apart (normal x, y, z, then the
// constant), the active ones flagged in the mask at +0x9C. A sphere wholly outside an active plane is culled.
inline bool OutsideFrustum(const std::uint8_t* culler, float x, float y, float z, float radius) noexcept {
    if (!culler) return false;
    std::uint32_t mask = 0;
    std::memcpy(&mask, culler + 0x9C, sizeof(mask));
    for (std::uint32_t i = 0; i < 6; ++i) {
        if (!((mask >> i) & 1)) continue;
        float plane[4];
        std::memcpy(plane, culler + 0x3C + 16 * i, sizeof(plane));
        if (plane[0] * x + plane[1] * y + plane[2] * z - plane[3] <= -radius) return true;
    }
    return false;
}
}  // namespace fl::lightmath
