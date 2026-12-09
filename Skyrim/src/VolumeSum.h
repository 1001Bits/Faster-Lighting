// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace REX::W32 {
struct ID3D11ShaderResourceView;
}

namespace fl::volume {
// Volumetric lighting sums its volume front to back with one compute dispatch per depth slice (SE 1.5.97: FUN_1412dc3a0,
// called from VolumetricLightingDescriptor::Render). [Volumetric] SinglePassSum: 0 leaves the game's sum; 1 makes the same
// sums in one dispatch; 2 runs the game's sum, then ours from a saved copy of the volume, and compares them on the graphics
// card. `timed`: the census times the sum (whichever runs). Render thread only.
bool Install(bool timed);
bool Installed() noexcept;
void Report();  // the check's counts since the last report (SinglePassSum 2)
// While set (VolumeReach), our sum stops each column at its own slice count; null: whole columns. Render thread only.
void SetLimits(REX::W32::ID3D11ShaderResourceView* limits) noexcept;
// True while VolumeReach already fused generate + sum into the accumulation volume (the separate sum step only runs its epilogue).
void SetFusedDone(bool done) noexcept;
bool InPlace() noexcept;          // our sum reads density from the accumulation UAV directly
bool OthersSumTheVolume();        // true when Community Shaders / Open Shaders already patch the volume sum
}  // namespace fl::volume
