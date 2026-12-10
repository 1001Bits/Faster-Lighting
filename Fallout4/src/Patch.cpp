// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Patch.h"

#include <Windows.h>

#include <format>

namespace fl::patch {
std::string ModuleOf(std::uintptr_t address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module) ||
        !module)
        return "no module";
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(module, path, MAX_PATH)) return "unknown module";
    return std::filesystem::path(path).filename().string();
}

std::uintptr_t HookCall(const char* name, std::uintptr_t site, std::uintptr_t expected, const void* thunk) {
    const auto* code = reinterpret_cast<const std::uint8_t*>(site);
    std::uintptr_t to = 0;
    if (site && code[0] == 0xE8) {
        std::int32_t rel = 0;
        std::memcpy(&rel, code + 1, 4);
        to = site + 5 + rel;
    }
    if (!site || to != expected) {
        logger::warn("{}: the call at {} is not the expected game call (it leads to {} in {}); left alone", name,
                     reinterpret_cast<const void*>(site), reinterpret_cast<const void*>(to), to ? ModuleOf(to) : std::string("nowhere"));
        return 0;
    }
    const auto original = F4SE::GetTrampoline().write_call<5>(site, reinterpret_cast<std::uintptr_t>(thunk));
    logger::info("{}: hooked the call at {}", name, reinterpret_cast<const void*>(site));
    return original;
}
}  // namespace fl::patch
