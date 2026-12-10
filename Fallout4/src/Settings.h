// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace fl {
struct Settings {
    bool enabled = true;
    bool runtimeEnabled = true;  // live master switch toggled from MCM / F4SE Menu Framework
    bool diagnostics = false;
    std::uint32_t reportSeconds = 60;
    bool census = false;
    bool censusGpuTimer = true;
    bool fusedTiledLighting = true;
    bool fastSAOBlur = true;
    std::uint32_t godraysUpdateEveryNthFrame = 2;
    bool developmentControls = false;
    std::string labTogglePart = "all";
};

const Settings& GetSettings() noexcept;
Settings& MutableSettings() noexcept;
void LoadSettings();
bool SaveSettings();
void ApplyLiveSettings() noexcept;
void InstallMcmWatcher() noexcept;
void PollMcmChanges() noexcept;
}  // namespace fl
