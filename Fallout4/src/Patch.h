// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

namespace fl::patch {
// The module that holds `address`, for log lines.
std::string ModuleOf(std::uintptr_t address);
// Hooks the call (E8 rel32) at `site`, which must call `expected`. Returns the original target, or 0 when the site holds
// something else (another mod's hook, another game build), in which case nothing is written and the reason is logged.
std::uintptr_t HookCall(const char* name, std::uintptr_t site, std::uintptr_t expected, const void* thunk);
// Hooks an IAT import by module and export name in the main game executable. Returns the original function address, or 0.
std::uintptr_t HookImport(const char* name, const char* dllName, const char* procName, const void* thunk);
}  // namespace fl::patch
