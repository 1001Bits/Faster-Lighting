// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace fl::saoblur {
bool Install();
bool Installed() noexcept;
void SetEnabled(bool on) noexcept;
bool Enabled() noexcept;
std::uint64_t TakeDispatches() noexcept;
void SetInSAOPass(bool in) noexcept;
bool InSAOPass() noexcept;
}  // namespace fl::saoblur
