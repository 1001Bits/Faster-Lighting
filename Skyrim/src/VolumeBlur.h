// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace fl::blur {
// Replaces Skyrim SE 1.5.97's two-pass H/V volumetric blur (FUN_1412ea290 -> FUN_1412ea3c0 / FUN_1412ea5e0, where the
// vertical pass uses uncoalesced 1x570 threadgroups) with a single fused 2D groupshared compute pass.
// FUN_1412e49a0 alternates inRt and outRt every frame between kIMAGESPACE_VOLUMETRIC_LIGHTING (43) and
// kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS (44), so inRt != outRt always (zero copy needed).
bool Install();
bool Installed() noexcept;
// Called from Census's VolumeFilterThunk wrapping FUN_1412ea290(mgr, inRt, outRt, tempRt, flag).
// Returns true if the fused blur handled this frame (caller returns outRt and skips originalVolumeFilter).
bool TryRun(std::int32_t inRtIdx, std::int32_t outRtIdx);
}  // namespace fl::blur
