// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace fl::frames {
// Chains the game swap chain's Present in its vtable: counts presented frames and drives the census at every Present.
bool Install();
bool Installed() noexcept;
std::uint64_t Count() noexcept;
}  // namespace fl::frames
