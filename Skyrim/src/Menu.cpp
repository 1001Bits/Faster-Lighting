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

    ImGui::SeparatorText("God Rays (Volumetric Lighting)");
    const bool othersSum = volume::OthersSumTheVolume();
    if (othersSum) {
        ImGui::TextDisabled("Community Shaders / Open Shaders handles the main god-ray pass; faster blur stays active.");
    } else {
        bool singlePass = s.volumetricSinglePassSum != 0;
        if (volume::Installed()) {
            if (ImGui::Checkbox("Faster god rays", &singlePass)) {
                s.volumetricSinglePassSum = singlePass ? 1 : 0;
                SaveSetting(L"Volumetric", L"SinglePassSum", singlePass ? L"1" : L"0");
            }
            ImGui::TextDisabled("Combines Skyrim's god-ray passes into a single faster pass with the same look.");
        }

        if (!REL::Module::IsVR() && census::VolumetricInstalled()) {
            static constexpr const char* kEveryLabels[]{"Every frame", "Every 2nd frame (recommended)", "Every 3rd frame", "Every 4th frame"};
            const int currentIdx = std::clamp(static_cast<int>(s.volumetricEvery) - 1, 0, 3);
            if (ImGui::BeginCombo("God-ray update rate", kEveryLabels[currentIdx])) {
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
            ImGui::TextDisabled("Updates god rays every few frames and blends them in between for extra GPU savings.");
        }
    }

    if (blur::Installed() && census::FilterInstalled()) {
        bool fastBlur = s.volumetricFastBlur;
        if (ImGui::Checkbox("Faster god-ray blur", &fastBlur)) {
            s.volumetricFastBlur = fastBlur;
            SaveSetting(L"Volumetric", L"FastBlur", fastBlur ? L"1" : L"0");
        }
        ImGui::TextDisabled("Replaces the slow two-pass god-ray blur with one faster pass.");
    }

    ImGui::SeparatorText("Point Lights");
    if (census::LodInstalled()) {
        bool dead = s.detailDeadLights;
        if (ImGui::Checkbox("Remove dead lights", &dead)) {
            s.detailDeadLights = dead;
            if (!dead) detail::Reset();
            SaveSetting(L"LightDetail", L"DeadLights", dead ? L"1" : L"0");
        }
        ImGui::TextDisabled("Skips point lights that have faded out, are pitch black, or have zero radius.");
    }

    if (census::PointLightsInstalled()) {
        bool compact = s.detailCompactZeroLights;
        if (ImGui::Checkbox("Clean up lit draws", &compact)) {
            s.detailCompactZeroLights = compact;
            SaveSetting(L"LightDetail", L"CompactZeroLights", compact ? L"1" : L"0");
        }
        ImGui::TextDisabled("Strips leftover faded-out point lights from objects before they render.");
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
