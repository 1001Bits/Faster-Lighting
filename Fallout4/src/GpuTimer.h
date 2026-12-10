// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>

namespace fl::gpu {
// Graphics-card time of chosen render spans, from timestamp queries read back without waiting (render thread only).
// Spans may nest: the whole light pass holds its tiled, raster, shadow-light (Shadow: lamps, Sun: directional) and godray parts.
enum class Span : std::uint8_t {
    Lights = 0,
    TiledDepth,
    TiledCull,
    TiledShade,
    Shadow,
    GodraysAccum,
    GodraysApply,
    Sun,
    SAO,
    SAOOtherCS,
    SAOBlur,
    HBAO,
    Composite,
    Count
};
inline constexpr std::size_t kSpans = static_cast<std::size_t>(Span::Count);

struct Totals {
    std::array<double, kSpans> ms{};  // per timed frame
    double frameMs{}, busyMs{};       // Present to Present, and first to last query of the frame
    std::uint32_t untimed{}, frames{};
};

void Enable(bool on) noexcept;
void Begin(Span kind) noexcept;
void End(Span kind) noexcept;
void FrameEnd() noexcept;  // at Present
Totals Take() noexcept;
}  // namespace fl::gpu
