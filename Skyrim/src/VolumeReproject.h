// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::reproject {
// Temporal reprojection for [Volumetric] UpdateEveryNthFrame > 1 (SE 1.5.97).
// On a generated frame: saves the summed accumulation volume and camera matrices.
void OnGenerated(void* descriptor);
// On a reused frame (after volumeConstants updated 0x3232F10): warps the saved volume into the current frustum
// (or skips warp if the camera and sun did not move). Returns false if a large teleport occurred and a fresh build is needed.
bool TryReproject(void* descriptor);
}  // namespace fl::reproject
