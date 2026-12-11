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

std::uintptr_t HookImport(const char* name, const char* dllName, const char* procName, const void* thunk) {
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return 0;

    for (auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        const auto* modName = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(modName, dllName) != 0) continue;
        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;

        auto* ilt = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; ilt->u1.AddressOfData; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(ilt->u1.Ordinal)) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(byName->Name), procName) != 0) continue;

            DWORD oldProt = 0;
            if (!VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), PAGE_READWRITE, &oldProt)) {
                logger::warn("{}: VirtualProtect failed for {}!{}", name, dllName, procName);
                return 0;
            }
            const auto original = static_cast<std::uintptr_t>(iat->u1.Function);
            iat->u1.Function = reinterpret_cast<ULONGLONG>(thunk);
            VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), oldProt, &oldProt);
            logger::info("{}: hooked IAT {}!{} (prev={})", name, dllName, procName, reinterpret_cast<const void*>(original));
            return original;
        }
    }
    logger::warn("{}: IAT entry {}!{} not found", name, dllName, procName);
    return 0;
}
}  // namespace fl::patch
