// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace REX::W32 {
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
}  // namespace REX::W32

// Coarse min/max depth grid for conservative light occlusion culling: the main view's depth buffer, reduced on the GPU to
// a grid of tiles holding the nearest and deepest depth of every pixel (including sky), read back without waiting.
namespace fl::receivers {
// Row-major with row vectors, as DirectXMath and the engine keep them: out = in * m, the translation in m[12..14].
using Matrix = std::array<double, 16>;

inline bool Invert(const Matrix& m, Matrix& out) noexcept {
    const double s0 = m[0] * m[5] - m[4] * m[1], s1 = m[0] * m[6] - m[4] * m[2], s2 = m[0] * m[7] - m[4] * m[3];
    const double s3 = m[1] * m[6] - m[5] * m[2], s4 = m[1] * m[7] - m[5] * m[3], s5 = m[2] * m[7] - m[6] * m[3];
    const double c0 = m[8] * m[13] - m[12] * m[9], c1 = m[8] * m[14] - m[12] * m[10], c2 = m[8] * m[15] - m[12] * m[11];
    const double c3 = m[9] * m[14] - m[13] * m[10], c4 = m[9] * m[15] - m[13] * m[11], c5 = m[10] * m[15] - m[14] * m[11];
    const double det = s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0;
    if (!std::isfinite(det) || det == 0.0) return false;
    const double k = 1.0 / det;
    out = {(m[5] * c5 - m[6] * c4 + m[7] * c3) * k,   (-m[1] * c5 + m[2] * c4 - m[3] * c3) * k,
           (m[13] * s5 - m[14] * s4 + m[15] * s3) * k, (-m[9] * s5 + m[10] * s4 - m[11] * s3) * k,
           (-m[4] * c5 + m[6] * c2 - m[7] * c1) * k,  (m[0] * c5 - m[2] * c2 + m[3] * c1) * k,
           (-m[12] * s5 + m[14] * s2 - m[15] * s1) * k, (m[8] * s5 - m[10] * s2 + m[11] * s1) * k,
           (m[4] * c4 - m[5] * c2 + m[7] * c0) * k,   (-m[0] * c4 + m[1] * c2 - m[3] * c0) * k,
           (m[12] * s4 - m[13] * s2 + m[15] * s0) * k, (-m[8] * s4 + m[9] * s2 - m[11] * s0) * k,
           (-m[4] * c3 + m[5] * c1 - m[6] * c0) * k,  (m[0] * c3 - m[1] * c1 + m[2] * c0) * k,
           (-m[12] * s3 + m[13] * s1 - m[14] * s0) * k, (m[8] * s3 - m[9] * s1 + m[10] * s0) * k};
    for (const double v : out)
        if (!std::isfinite(v)) return false;
    return true;
}

inline constexpr std::uint32_t maxColumns = 256;
// Tiles of about 30 pixels at 1080p: a grid of about 64 x 36 at any 16:9 size.
inline std::uint32_t TileSize(std::uint32_t width, std::uint32_t height) noexcept {
    const auto tile = std::max<std::uint32_t>(8, (height + 18) / 36);
    return std::max(tile, (width + maxColumns - 1) / maxColumns);
}

struct Grid {
    std::uint64_t frame{};                        // the frame number given to the Capture it came from
    std::uint32_t width{}, height{};              // the depth area read, in pixels
    std::uint32_t tileSize{}, columns{}, rows{};  // tiles at the right and bottom are cut by the edge
    bool reversed{};                              // false: near 0, far 1, as Skyrim SE draws
    Matrix viewProj{}, inverse{};                 // the main camera's of that frame
    std::array<double, 3> origin{};               // world position the matrices' space is relative to
    // Per tile, row by row: the nearest and deepest device depth of every pixel (including sky).
    std::vector<float> minDepth, maxDepth;
    [[nodiscard]] float FarDepth() const noexcept { return reversed ? 0.0f : 1.0f; }
};

// Once per frame on the render thread, after the main scene's depth is final and while the depth buffer is not bound for writing.
void Capture(REX::W32::ID3D11DeviceContext* context, REX::W32::ID3D11ShaderResourceView* depth, std::uint32_t width,
             std::uint32_t height, const float viewProj[16], std::uint64_t frame, const double origin[3] = nullptr,
             bool reversed = false);
// The newest finished readback; false while there is none. Any thread.
bool Latest(Grid& out);
// Releases every GPU object and forgets the last readback.
void Shutdown();
}  // namespace fl::receivers
