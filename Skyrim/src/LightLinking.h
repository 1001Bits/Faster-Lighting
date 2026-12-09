// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace RE {
class BSLight;
}

namespace fl::linking {
// Every frame the game re-links each dynamic point light to the geometry around it (EnableLight, a scene walk whose links
// search the light's object list linearly). Before a walk runs, a read-only copy of the walk collects the geometry the
// light would be linked to; when that is exactly the light's current object list, and the light is already in each of
// those objects' light lists, the walk would change nothing and is skipped. Anything uncertain gets the real walk.
bool Install();
bool Installed() noexcept;

// Development toggle: On <-> Vanilla (Check stays Check).
void Toggle();
const char* ModeName() noexcept;

struct Stats {
    std::uint64_t frames{};      // per-frame light loops seen (main scene node)
    std::uint64_t calls{};       // EnableLight calls from the per-frame loop
    std::uint64_t eligible{};    // exterior dynamic point lights the copy can handle
    std::uint64_t skipped{};     // walks skipped (On) or that would be skipped (Check)
    std::uint64_t walkedMoved{};      // eligible, but moved or resized since its last walk (On: walked without the copy)
    std::uint64_t walkedDiffer{};     // eligible, but the copy found a different object list
    std::uint64_t walkedAbsent{};     // eligible, same list, but some object lacks the light
    std::uint64_t walkedUncertain{};  // eligible, but a test sat on its boundary or the copy hit a limit
    std::uint64_t notInterior{};      // not eligible: interior (a portal graph with rooms)
    std::uint64_t notShadow{};        // not eligible: shadow-casting light
    std::uint64_t notOther{};         // not eligible: other scene node, restricted light, hidden or faded light, ...
    std::uint64_t checked{};          // Check: skips verified against the real walk
    std::uint64_t mismatches{};       // Check: a predicted skip whose real walk changed the lists (must stay 0)
    std::uint64_t mirrorMisses{};     // a real walk whose result differed from the copy's prediction (copy fidelity)
    std::uint64_t mirrorVerified{};   // real walks whose result matched the copy's prediction
    double walkMs{};             // real walks, total
    double skippableWalkMs{};    // Check: real walks of lights the gate would skip (the saving On would make)
    double mirrorMs{};           // the copy, total
    std::uint64_t linksSeen{};   // objects collected by the copy, total
};
Stats Take() noexcept;

// The time this frame's real walk of a light took (ms), or a negative number when it was not walked this frame.
float LastWalkMs(const RE::BSLight* light) noexcept;
}  // namespace fl::linking
