// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::census {
// Counting only, nothing changes in the game: lights the screen-size fade and the dead-light guard would drop (light
// detail), lights and shadow lamps hidden behind last frame's depth (hidden lights), shadow-lamp choice, and the graphics
// card's time on lamp shadow maps and the shadow-mask pass. Reported with the light-linking counters every ReportSeconds.
bool Install();
bool VolumetricInstalled() noexcept;
bool LodInstalled() noexcept;
bool PointLightsInstalled() noexcept;
bool FilterInstalled() noexcept;
// At every game Present (render thread): GPU timer frame end, the depth grid's capture, the periodic report.
void OnPresent();
// The report without census counters, for light linking alone (main thread or any).
void Report();
// Light detail's hidden lights (main thread, light loop): whether the sphere lies behind the visible depth of a grid at most
// maxAge captures old, widened by the camera's movement since then. Starts the depth capture on first use (SE/AE only).
bool SphereHidden(const RE::NiPoint3& at, float radius, std::uint32_t maxAge);
float ScreenPixelsPerTangent();
// Drawn size of the main depth target with dynamic resolution applied.
bool DrawnSize(std::uint32_t& width, std::uint32_t& height);
}  // namespace fl::census
