// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace RE {
class BSLight;
class NiPoint3;
}

namespace fl::detail {
// Light detail, run from the game's light LOD call (it writes a light's LOD dimmer and cull flag every frame and marks the
// light's objects for a light-list rebuild when the light goes in or out, or its dimmer crosses zero).
//  - Dead lights: a light that lights nothing (no radius, black, faded to zero) is held culled. Pixel-exact.
//  - Screen size: a fading light smaller than MinPixels on screen is held culled, and dims from FadePixels down. It can only
//    fade earlier than the game's own distance fade.
//  - Hidden lights (option): a light whose whole sphere lies behind last frame's visible depth, two frames running, and
//    that stays well away from the camera, is held culled until the depth shows it again (SE/AE).
// Shadow lights are never touched.
struct Stats {
    std::uint64_t calls, dead, tiny, hidden, dimmed, transitions;
};
bool Active() noexcept;
// Before the game's call. True: the light is held culled this frame and the game's call is skipped for it.
// cameraPos: cached world camera position for this frame (may be null).
// culler: the LOD call's culling process (its frustum planes), used to skip the depth test for lights the call will cull
// anyway; may be null.
bool Hold(RE::BSLight* light, float pixelsPerTangent, const RE::NiPoint3* cameraPos, const void* culler) noexcept;
// After the game's call: the screen-size fade band.
void Fade(RE::BSLight* light, float pixelsPerTangent, const RE::NiPoint3* cameraPos) noexcept;
Stats Take() noexcept;
void Reset() noexcept;  // forget held and hidden-tested lights (the game's own call has taken them back)
}  // namespace fl::detail
