// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::census {
// Counting only, nothing changes in the game: lights tested per frame and how the game draws them (culled, tiled, raster),
// and the graphics card's time on the light pass and its parts. Reported every ReportSeconds.
bool Install();
// At every game Present (render thread): the GPU timer's frame end and the periodic report.
void OnPresent();
}  // namespace fl::census
