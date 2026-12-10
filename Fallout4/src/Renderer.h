// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include "PCH.h"

#include <array>
#include <cstdint>

namespace fl::renderer {
// CommonLibF4's RE::BSGraphics::RendererData::GetSingleton() uses an OG-only REL::ID(1235449) that crashes on NG/AE/VR.
// BSGraphics::Renderer embeds RendererData at +0x10 (verified identical layout across OG 1.10.163, NG 1.10.984,
// AE 1.11.191 / 1.11.221 / 1.11.240, and VR 1.2.72 in Combined Ghidra).
inline RE::BSGraphics::RendererData* Data() noexcept {
    static RE::BSGraphics::RendererData* cached = []() -> RE::BSGraphics::RendererData* {
        struct Entry {
            REL::Version version;
            std::uintptr_t gRenderer;
        };
        constexpr std::array<Entry, 6> kTable{{
            {REL::Version{1, 10, 163, 0}, 0x61E0900},
            {REL::Version{1, 10, 984, 0}, 0x3769600},
            {REL::Version{1, 11, 191, 0}, 0x3A0F400},
            {REL::Version{1, 11, 221, 0}, 0x3A0F480},
            {REL::Version{1, 11, 240, 0}, 0x3A25D00},
            {REL::Version{1, 2, 72, 0}, 0x6239340},
        }};
        const auto v = REL::Module::get().version();
        const auto base = REL::Module::get().base();
        for (const auto& e : kTable) {
            if (e.version == v) {
                return reinterpret_cast<RE::BSGraphics::RendererData*>(base + e.gRenderer + 0x10);
            }
        }
        return nullptr;
    }();
    return cached;
}
}  // namespace fl::renderer
