// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Menu.h"

#include "Census.h"
#include "LightDetail.h"
#include "LightLinking.h"
#include "Settings.h"
#include "VolumeBlur.h"
#include "VolumeSum.h"

#pragma warning(push)
#pragma warning(disable : 4099 5054)
#include "SKSEMenuFramework.h"
#pragma warning(pop)

#include <algorithm>
#include <cmath>
#include <format>

namespace fl::menu {
namespace {
bool smfAvailable = false;
bool flickAvailable = false;
bool csDetected = false;
bool masterOn = true;
Settings savedOnState{};

void SetMaster(bool on) {
    if (on == masterOn) return;
    auto& s = MutableSettings();
    masterOn = on;
    if (!on) {
        savedOnState = s;
        s.detailDeadLights = false;
        s.detailCompactZeroLights = false;
        s.detailHiddenLights = false;
        s.detailMinPixels = 0.0f;
        s.detailFadePixels = 0.0f;
        s.volumetricEvery = 1;
        s.volumetricSinglePassSum = 0;
        s.volumetricFastBlur = false;
        s.volumetricSkipUnseenOn = false;
        detail::Reset();
    } else {
        s.detailDeadLights = savedOnState.detailDeadLights;
        s.detailCompactZeroLights = savedOnState.detailCompactZeroLights;
        s.detailHiddenLights = savedOnState.detailHiddenLights;
        s.detailMinPixels = savedOnState.detailMinPixels;
        s.detailFadePixels = savedOnState.detailFadePixels;
        s.volumetricEvery = savedOnState.volumetricEvery;
        s.volumetricSinglePassSum = savedOnState.volumetricSinglePassSum;
        s.volumetricFastBlur = savedOnState.volumetricFastBlur;
        s.volumetricSkipUnseenOn = savedOnState.volumetricSkipUnseenOn;
    }
    if (linking::Installed() && s.linkMode == LinkMode::On) linking::Toggle();
    SaveSetting(L"General", L"Enabled", on ? L"1" : L"0");
    logger::info("Menu: Faster Lighting {}", on ? "enabled" : "disabled");
}

void __stdcall Render() {
    auto& s = MutableSettings();

    ImGui::SeparatorText("Faster Lighting");
    if (csDetected) {
        ImGui::TextWrapped("Community Shaders / Open Shaders detected. Faster Lighting has automatically stepped back because "
                           "Community Shaders already handles volumetric lighting and point-light optimization.");
        return;
    }
    if (!s.enabled) {
        ImGui::TextWrapped("Faster Lighting is turned off in FasterLighting.ini. Enable it below and restart the game.");
        static bool queuedEnable = false;
        if (ImGui::Checkbox("Enable on next launch", &queuedEnable)) {
            SaveSetting(L"General", L"Enabled", queuedEnable ? L"1" : L"0");
        }
        return;
    }

    bool enabled = masterOn;
    if (ImGui::Checkbox("Enabled", &enabled)) SetMaster(enabled);
    ImGui::TextDisabled("Turns all of Faster Lighting on or off right away.");

    if (!masterOn) ImGui::BeginDisabled();

    ImGui::SeparatorText("Volumetric Lighting");
    const bool othersSum = volume::OthersSumTheVolume();
    if (othersSum) {
        ImGui::TextDisabled("Community Shaders / Open Shaders handles volumetric raymarching; fused blur stays active.");
    } else {
        bool singlePass = s.volumetricSinglePassSum != 0;
        if (volume::Installed()) {
            if (ImGui::Checkbox("Single-Pass Volumetric Raymarch", &singlePass)) {
                s.volumetricSinglePassSum = singlePass ? 1 : 0;
                SaveSetting(L"Volumetric", L"SinglePassSum", singlePass ? L"1" : L"0");
            }
            ImGui::TextDisabled("Fuses volumetric density generation and front-to-back summation into one compute pass.");
        }

        if (!REL::Module::IsVR() && census::VolumetricInstalled()) {
            static constexpr const char* kEveryLabels[]{"Every frame", "Every 2nd frame (recommended)", "Every 3rd frame", "Every 4th frame"};
            const int currentIdx = std::clamp(static_cast<int>(s.volumetricEvery) - 1, 0, 3);
            if (ImGui::BeginCombo("Volumetric Update Cadence", kEveryLabels[currentIdx])) {
                for (int i = 0; i < 4; ++i) {
                    const bool selected = i == currentIdx;
                    if (ImGui::Selectable(kEveryLabels[i], selected) && !selected) {
                        s.volumetricEvery = static_cast<std::uint32_t>(i + 1);
                        SaveSetting(L"Volumetric", L"UpdateEveryNthFrame", std::to_wstring(s.volumetricEvery).c_str());
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::TextDisabled("Rebuilds the 3D volumetric lighting volume every N frames with temporal reprojection in between.");
        }
    }

    if (blur::Installed() && census::FilterInstalled()) {
        bool fastBlur = s.volumetricFastBlur;
        if (ImGui::Checkbox("Fused Volumetric Blur", &fastBlur)) {
            s.volumetricFastBlur = fastBlur;
            SaveSetting(L"Volumetric", L"FastBlur", fastBlur ? L"1" : L"0");
        }
        ImGui::TextDisabled("Replaces the two-pass H/V volumetric blur with a single 2D groupshared compute pass.");
    }

    ImGui::SeparatorText("Point Lights");
    if (census::LodInstalled()) {
        bool dead = s.detailDeadLights;
        if (ImGui::Checkbox("Dead Light Culling", &dead)) {
            s.detailDeadLights = dead;
            if (!dead) detail::Reset();
            SaveSetting(L"LightDetail", L"DeadLights", dead ? L"1" : L"0");
        }
        ImGui::TextDisabled("Removes zero-radius, black, and faded-out point lights from active light lists.");
    }

    if (census::PointLightsInstalled()) {
        bool compact = s.detailCompactZeroLights;
        if (ImGui::Checkbox("Zero-Weight Light Compaction", &compact)) {
            s.detailCompactZeroLights = compact;
            SaveSetting(L"LightDetail", L"CompactZeroLights", compact ? L"1" : L"0");
        }
        ImGui::TextDisabled("Compacts zero-weight point lights out of each draw's shader constants before rendering.");
    }

    if (!masterOn) ImGui::EndDisabled();
}
}  // namespace

void Register() {
    if (!menuFramework) menuFramework = GetModuleHandleW(L"SKSEMenuFramework.dll");
    if (!menuFramework) return;
    smfAvailable = true;
    SKSEMenuFramework::SetSection("Faster Lighting");
    SKSEMenuFramework::AddSectionItem("Settings", Render);
    logger::info("Settings page added to SKSE Menu Framework");
}

void MarkFlickAvailable() noexcept { flickAvailable = true; }
bool Available() noexcept { return smfAvailable || flickAvailable; }
bool MasterEnabled() noexcept { return masterOn; }
void SetMasterEnabled(bool on) { SetMaster(on); }
void MarkCommunityShadersDetected() noexcept { csDetected = true; }
bool CommunityShadersDetected() noexcept { return csDetected; }
}  // namespace fl::menu
