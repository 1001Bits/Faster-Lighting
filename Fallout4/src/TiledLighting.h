// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace fl::tiled {
bool Install();
void OnGameDataReady() noexcept;
bool Installed() noexcept;
void SetEnabled(bool on) noexcept;
bool Enabled() noexcept;
std::uint64_t TakeDispatches() noexcept;
}  // namespace fl::tiled
