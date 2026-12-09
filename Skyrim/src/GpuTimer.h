// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace fl::gpu {
// Census: how long the graphics card spends on lamp shadow maps and on the shadow-mask pass each frame, and its time from
// one frame's end to the next, with timestamp queries read a few frames late without waiting. Render thread only.
void Enable(bool on) noexcept;
// Lamp maps, the shadow-mask pass, volumetric lighting (its composite, or all of it), the main view's depth, world and
// first-person passes, volumetric lighting's two volume steps, and its screen steps (the apply and the pass after it).
enum class Span : std::uint8_t {
    Lamp = 1,
    Mask = 2,
    Volumetric = 3,
    Depth = 4,
    World = 5,
    FirstPerson = 6,
    VolumeGenerate = 7,
    VolumeSum = 8,
    VolumeApply = 9,
    VolumeFilter = 10,
    Census = 11,  // the census's own measuring passes
    SAO = 12      // screen-space ambient occlusion (BSImagespaceShaderISSAOBlurH::FUN)
};
constexpr std::size_t kSpanKinds = 13;
void Begin(Span kind) noexcept;  // before a pass; a span begun inside another counts toward the outer one
void End() noexcept;             // after it
// Like Begin/End, but timed on its own when begun inside another span: the outer span's interval ends before it and a new
// one of the outer kind starts after it, so the outer span's time leaves it out.
void BeginSplit(Span kind) noexcept;
void EndSplit() noexcept;
std::uint8_t OpenSpan() noexcept;  // the kind of the span open now on the render thread, or 0
void FrameEnd() noexcept;  // at Present, before the game's own Present

struct Totals {
    double lampMs{};       // mean GPU ms per frame drawing lamp shadow maps
    double maskMs{};       // mean GPU ms per frame in the shadow-mask pass
    double volumetricMs{}; // mean GPU ms per frame in the volumetric-lighting effect
    double depthMs{};      // mean GPU ms per frame in the main view's depth pass
    double worldMs{};      // mean GPU ms per frame in the main view's world pass (lit geometry, effects)
    double firstPersonMs{};  // mean GPU ms per frame drawing the first-person view
    double volumeGenerateMs{};  // volumetric lighting: filling the volume (part of volumetricMs)
    double volumeSumMs{};       // volumetric lighting: summing it front to back, one dispatch per depth slice (part of volumetricMs)
    double volumeApplyMs{};     // volumetric lighting: the volume applied to the screen (part of volumetricMs)
    double volumeFilterMs{};    // volumetric lighting: the screen pass after the apply (part of volumetricMs)
    double censusMs{};          // the census's own measuring passes (in no other figure)
    double saoMs{};             // screen-space ambient occlusion (split out of worldMs)
    double frameMs{};      // mean GPU ms from one frame's end to the next
    double busyMs{};       // mean GPU ms from a frame's first command to its Present (its work plus any idle inside it)
    std::uint32_t untimedSpans{};  // spans begun on another thread than the one presenting (not timed)
    std::uint32_t frames{};
};
// Means over the frames read since the last call.
Totals Take() noexcept;
}  // namespace fl::gpu
