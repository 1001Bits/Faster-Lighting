// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Menu.h"

#include "Census.h"
#include "LightDetail.h"
#include "Settings.h"
#include "VolumeBlur.h"
#include "VolumeSum.h"

#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4996 5054)
#include "flick/FUCK_API.h"
#pragma warning(pop)

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <format>

namespace fl::menu {
void MarkFlickAvailable() noexcept;

namespace {
bool ConnectFlick(const char* pluginName) {
    HMODULE handle = GetModuleHandleW(L"FUCK.dll");
    if (!handle) handle = GetModuleHandleW(L"FLICK.dll");
    if (!handle) return false;
    auto fetcher = reinterpret_cast<void* (*)()>(GetProcAddress(handle, "RequestFUCK"));
    if (!fetcher) return false;
    auto* iface = static_cast<::FUCK_Interface*>(fetcher());
    // We only call v1 interface functions, so any FLICK host v1+ works cleanly.
    if (!iface || iface->version < 1) return false;
    FUCK::GetInterface() = iface;
    FUCK::g_pluginName = pluginName;
    if (iface->LoadTranslation) iface->LoadTranslation(pluginName);
    logger::info("Connected to FLICK API version {}", iface->version);
    return true;
}

class SettingsTool final : public FUCK::ITool {
public:
    const char* Name() const override { return "Settings"; }
    const char* Group() const override { return "Faster Lighting"; }

    void Draw() override {
        auto& s = MutableSettings();

        FUCK::Header("General");
        if (CommunityShadersDetected()) {
            FUCK::TextWrapped("Community Shaders / Open Shaders detected. Faster Lighting has automatically stepped back because "
                              "Community Shaders already handles volumetric lighting and point-light optimization.");
            return;
        }
        if (!s.enabled) {
            FUCK::TextWrapped("Faster Lighting is turned off in FasterLighting.ini. Enable it below and restart the game.");
            static bool queuedEnable = false;
            if (FUCK::ToggleButton("Enable on next launch", &queuedEnable)) {
                SaveSetting(L"General", L"Enabled", queuedEnable ? L"1" : L"0");
            }
            return;
        }

        bool enabled = MasterEnabled();
        if (FUCK::ToggleButton("Enabled", &enabled)) SetMasterEnabled(enabled);
        FUCK::SetTooltip("Turns all of Faster Lighting on or off right away.");

        const bool masterOn = MasterEnabled();
        if (!masterOn) FUCK::BeginDisabled(true);

        FUCK::Spacing();
        FUCK::Header("Volumetric Lighting");
        const bool othersSum = volume::OthersSumTheVolume();
        if (othersSum) {
            FUCK::TextDisabled("Community Shaders / Open Shaders handles volumetric raymarching; fused blur stays active.");
        } else {
            bool singlePass = s.volumetricSinglePassSum != 0;
            if (volume::Installed()) {
                if (FUCK::ToggleButton("Single-Pass Volumetric Raymarch", &singlePass)) {
                    s.volumetricSinglePassSum = singlePass ? 1 : 0;
                    SaveSetting(L"Volumetric", L"SinglePassSum", singlePass ? L"1" : L"0");
                }
                FUCK::SetTooltip("Fuses volumetric density generation and front-to-back summation into one compute pass.");
            }

            if (!REL::Module::IsVR() && census::VolumetricInstalled()) {
                static constexpr const char* kEveryLabels[]{"Every frame", "Every 2nd frame (recommended)", "Every 3rd frame", "Every 4th frame"};
                int currentIdx = std::clamp(static_cast<int>(s.volumetricEvery) - 1, 0, 3);
                if (FUCK::Combo("Volumetric Update Cadence", &currentIdx, kEveryLabels, 4)) {
                    s.volumetricEvery = static_cast<std::uint32_t>(currentIdx + 1);
                    SaveSetting(L"Volumetric", L"UpdateEveryNthFrame", std::to_wstring(s.volumetricEvery).c_str());
                }
                FUCK::SetTooltip("Rebuilds the 3D volumetric lighting volume every N frames with temporal reprojection in between.");
            }
        }

        if (blur::Installed() && census::FilterInstalled()) {
            bool fastBlur = s.volumetricFastBlur;
            if (FUCK::ToggleButton("Fused Volumetric Blur", &fastBlur)) {
                s.volumetricFastBlur = fastBlur;
                SaveSetting(L"Volumetric", L"FastBlur", fastBlur ? L"1" : L"0");
            }
            FUCK::SetTooltip("Replaces the two-pass H/V volumetric blur with a single 2D groupshared compute pass.");
        }

        FUCK::Spacing();
        FUCK::Header("Point Lights");
        if (census::LodInstalled()) {
            bool dead = s.detailDeadLights;
            if (FUCK::ToggleButton("Dead Light Culling", &dead)) {
                s.detailDeadLights = dead;
                if (!dead) detail::Reset();
                SaveSetting(L"LightDetail", L"DeadLights", dead ? L"1" : L"0");
            }
            FUCK::SetTooltip("Removes zero-radius, black, and faded-out point lights from active light lists.");
        }

        if (census::PointLightsInstalled()) {
            bool compact = s.detailCompactZeroLights;
            if (FUCK::ToggleButton("Zero-Weight Light Compaction", &compact)) {
                s.detailCompactZeroLights = compact;
                SaveSetting(L"LightDetail", L"CompactZeroLights", compact ? L"1" : L"0");
            }
            FUCK::SetTooltip("Compacts zero-weight point lights out of each draw's shader constants before rendering.");
        }

        if (!masterOn) FUCK::EndDisabled();
    }
};

SettingsTool settingsTool;
}  // namespace

void RegisterFlick() {
    if (!ConnectFlick("FasterLighting")) return;
    MarkFlickAvailable();
    FUCK::RegisterTool(&settingsTool);
    logger::info("Settings page added to FLICK");
}
}  // namespace fl::menu
