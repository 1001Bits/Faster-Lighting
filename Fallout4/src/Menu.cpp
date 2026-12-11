// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Menu.h"

#include "Godrays.h"
#include "SAOBlur.h"
#include "Settings.h"
#include "TiledLighting.h"

#include <Windows.h>

namespace fl::menu {
namespace {
using RenderFn = void(__stdcall*)();

struct F4MenuApi {
    void (*addSectionItem)(const char*, RenderFn){};
    bool (*checkbox)(const char*, bool*){};
    void (*textDisabled)(const char*, ...){};
    void (*textWrapped)(const char*, ...){};
    void (*separator)(){};
    void (*separatorText)(const char*){};
    void (*beginDisabled)(bool){};
    void (*endDisabled)(){};
    bool (*isItemHovered)(int){};
    void (*setTooltip)(const char*, ...){};

    bool Bind(HMODULE mod) noexcept {
        const auto get = [mod](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(mod, name));
            return fn != nullptr;
        };
        (void)get(textDisabled, "igTextDisabled");
        (void)get(textWrapped, "igTextWrapped");
        (void)get(separator, "igSeparator");
        (void)get(separatorText, "igSeparatorText");
        (void)get(beginDisabled, "igBeginDisabled");
        (void)get(endDisabled, "igEndDisabled");
        (void)get(isItemHovered, "igIsItemHovered");
        (void)get(setTooltip, "igSetTooltip");
        return get(addSectionItem, "AddSectionItem") && get(checkbox, "igCheckbox");
    }
};

F4MenuApi api{};
bool available = false;

void Tooltip(const char* text) noexcept {
    if (api.isItemHovered && api.setTooltip && api.isItemHovered(0)) api.setTooltip("%s", text);
}

void __stdcall RenderPage() {
    auto& s = MutableSettings();
    if (api.separatorText) {
        api.separatorText("Faster Lighting");
    } else if (api.separator) {
        api.separator();
    }
    if (api.textWrapped) {
        api.textWrapped("Changes apply right away and are saved automatically.");
    }

    bool changed = false;

    bool master = s.runtimeEnabled;
    if (api.checkbox("Enabled", &master)) {
        s.runtimeEnabled = master;
        changed = true;
    }
    if (api.textDisabled) api.textDisabled("Turns all of Faster Lighting on or off right away.");

    const bool disabled = !s.runtimeEnabled;
    if (disabled && api.beginDisabled) api.beginDisabled(true);

    if (api.separatorText) api.separatorText("Optimizations");
    else if (api.separator) api.separator();

    if (tiled::Installed()) {
        bool v = s.fusedTiledLighting;
        if (api.checkbox("Single-Pass 2.5D Tiled Lighting", &v)) {
            s.fusedTiledLighting = v;
            changed = true;
        }
        Tooltip("Fuses Fallout 4's three-pass tiled deferred lighting (depth bounds, tile cull, shade) into one compute pass.");
        if (api.textDisabled) api.textDisabled("Fused depth bounds, 2.5D tile culling, and shading pass.");
    }

    if (saoblur::Installed()) {
        bool v = s.fastSAOBlur;
        if (api.checkbox("Fused Bilateral SAO Blur", &v)) {
            s.fastSAOBlur = v;
            changed = true;
        }
        Tooltip("Fuses Fallout 4's two-pass H/V SAO blur into a single 2D groupshared compute pass.");
        if (api.textDisabled) api.textDisabled("Single-pass 2D groupshared bilateral SAO blur.");
    }

    if (!tiled::Installed() && !saoblur::Installed() && api.textDisabled) {
        api.textDisabled("Shader framework detected: Tiled Lighting and SAO Blur stepped back.");
    }

    if (godrays::Installed()) {
        bool v = s.godraysUpdateEveryNthFrame > 1;
        if (api.checkbox("Reprojected Alternating-Frame God Rays", &v)) {
            s.godraysUpdateEveryNthFrame = v ? 2u : 1u;
            changed = true;
        }
        Tooltip("Rebuilds volumetric god rays every 2nd frame and depth-reprojects them on in-between frames.");
        if (api.textDisabled) api.textDisabled("Half-rate volumetric accumulation with depth-based temporal reprojection.");
    }

    if (disabled && api.endDisabled) api.endDisabled();

    if (changed) {
        ApplyLiveSettings();
        SaveSettings();
    }
}
}  // namespace

bool Install() {
    if (available) return true;
    HMODULE mod = GetModuleHandleW(L"F4SEMenuFramework.dll");
    if (!mod) return false;
    if (!api.Bind(mod)) {
        logger::warn("Menu: F4SEMenuFramework.dll found but required exports are missing");
        return false;
    }
    // F4SEMenuFramework::AddSectionItem splits on '/' as "Section/Item".
    api.addSectionItem("Faster Lighting/Settings", &RenderPage);
    available = true;
    logger::info("Menu: registered Faster Lighting/Settings page in F4SE Menu Framework");
    return true;
}

bool Available() noexcept { return available; }
}  // namespace fl::menu
