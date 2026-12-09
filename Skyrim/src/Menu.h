// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::menu {
// Registers the Faster Lighting settings page in SKSE Menu Framework when it is installed (at SKSEPluginLoad).
void Register();
// Registers the Faster Lighting settings page in FLICK when it is installed (at kPostLoad, after all plugins load).
void RegisterFlick();
// True when SKSE Menu Framework or FLICK is installed (hooks stay armed so every menu switch works live).
bool Available() noexcept;
// Shared master toggle state between SKSE Menu Framework and FLICK.
bool MasterEnabled() noexcept;
void SetMasterEnabled(bool on);
}  // namespace fl::menu
