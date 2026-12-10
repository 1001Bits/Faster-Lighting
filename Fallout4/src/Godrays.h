// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace fl::godrays {
bool Install();
bool Installed() noexcept;
void SetUpdateEveryNthFrame(std::uint32_t n) noexcept;
std::uint32_t UpdateEveryNthFrame() noexcept;
struct Stats {
    std::uint64_t rendered{};
    std::uint64_t reused{};
};
Stats TakeStats() noexcept;
}  // namespace fl::godrays
