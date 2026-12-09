// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::froxel {
// Census (SE 1.5.97): how much of the volumetric-lighting volume the scene in front of the camera reaches, measured from the
// apply step's own inputs (the depth texture and the depth-to-slice table it samples) right after it ran. Slices behind the
// deepest one a column's pixels read are never used; their share is what skipping them could save. Render thread only.
void Measure();
void Report();
}  // namespace fl::froxel
