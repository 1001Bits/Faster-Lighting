// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Settings.h"

#include <Windows.h>

namespace fl {
namespace {
Settings settings;

std::wstring IniPath() {
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&IniPath), &self) && self) {
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(self, path, MAX_PATH)) return std::filesystem::path(path).replace_extension(L".ini").wstring();
    }
    return (std::filesystem::current_path() / L"Data" / L"SKSE" / L"Plugins" / L"FasterLighting.ini").wstring();
}
long Int(const std::wstring& path, const wchar_t* section, const wchar_t* key, long fallback, long low, long high) {
    wchar_t buffer[64]{};
    GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    if (!buffer[0]) return fallback;
    wchar_t* end = nullptr;
    const long value = std::wcstol(buffer, &end, 10);
    if (end == buffer) {
        logger::warn("{}: {} is not a number, using {}", std::filesystem::path(section).string(), std::filesystem::path(key).string(), fallback);
        return fallback;
    }
    return std::clamp(value, low, high);
}
float Float(const std::wstring& path, const wchar_t* section, const wchar_t* key, float fallback, float low, float high) {
    wchar_t buffer[64]{};
    GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    if (!buffer[0]) return fallback;
    wchar_t* end = nullptr;
    const float value = std::wcstof(buffer, &end);
    if (end == buffer || !std::isfinite(value)) return fallback;
    return std::clamp(value, low, high);
}
bool Bool(const std::wstring& path, const wchar_t* section, const wchar_t* key, bool fallback) {
    return Int(path, section, key, fallback ? 1 : 0, 0, 1) != 0;
}
std::string Text(const std::wstring& path, const wchar_t* section, const wchar_t* key) {
    wchar_t buffer[512]{};
    GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    return std::filesystem::path(buffer).string();
}
}  // namespace

const Settings& GetSettings() noexcept { return settings; }
Settings& MutableSettings() noexcept { return settings; }

void LoadSettings() {
    const auto path = IniPath();
    const bool found = std::filesystem::exists(path);
    Settings s{};
    s.enabled = Bool(path, L"General", L"Enabled", s.enabled);
    s.diagnostics = Bool(path, L"General", L"Diagnostics", s.diagnostics);
    s.developmentControls = Bool(path, L"General", L"DevelopmentControls", s.developmentControls);
    s.toggleKey = static_cast<std::uint32_t>(Int(path, L"General", L"ToggleKey", 68, 0, 255));
    s.reportSeconds = static_cast<std::uint32_t>(Int(path, L"General", L"ReportSeconds", 60, 5, 3600));

    s.linkMode = static_cast<LinkMode>(Int(path, L"LightLinking", L"Mode", 0, 0, 2));
    s.recordLimit = static_cast<std::uint32_t>(Int(path, L"LightLinking", L"RecordLimit", 8192, 64, 65536));

    s.detailDeadLights = Bool(path, L"LightDetail", L"DeadLights", s.detailDeadLights);
    s.detailCompactZeroLights = Bool(path, L"LightDetail", L"CompactZeroLights", s.detailCompactZeroLights);
    s.detailMinPixels = Float(path, L"LightDetail", L"MinPixels", s.detailMinPixels, 0.0f, 64.0f);
    s.detailFadePixels = Float(path, L"LightDetail", L"FadePixels", s.detailFadePixels, 0.0f, 128.0f);
    s.detailHiddenLights = Bool(path, L"LightDetail", L"HiddenLights", s.detailHiddenLights);
    if (s.detailFadePixels > 0.0f && s.detailFadePixels <= s.detailMinPixels) s.detailFadePixels = 0.0f;  // no band: a hard cut at MinPixels

    s.volumetricEvery = static_cast<std::uint32_t>(Int(path, L"Volumetric", L"UpdateEveryNthFrame", static_cast<long>(s.volumetricEvery), 1, 4));
    s.volumetricSinglePassSum = static_cast<std::int32_t>(Int(path, L"Volumetric", L"SinglePassSum", 1, 0, 2));
    s.volumetricSkipUnseen = static_cast<std::int32_t>(Int(path, L"Volumetric", L"SkipUnseen", 0, 0, 2));
    s.volumetricFastBlur = Bool(path, L"Volumetric", L"FastBlur", s.volumetricFastBlur);

    s.census = Bool(path, L"Census", L"Enabled", s.census);
    s.censusDepthGrid = Bool(path, L"Census", L"DepthGrid", s.censusDepthGrid);
    s.censusGpuTimer = Bool(path, L"Census", L"GpuTimer", s.censusGpuTimer);

    s.labConsole = Text(path, L"Lab", L"ConsoleOnMainMenu");
    s.labWorldConsole = Text(path, L"Lab", L"ConsoleInWorld");
    s.labTogglePart = Text(path, L"Lab", L"TogglePart");
    s.labToggleSeconds = static_cast<std::uint32_t>(Int(path, L"Lab", L"ToggleSeconds", 0, 0, 3600));
    s.labQuitSeconds = static_cast<std::uint32_t>(Int(path, L"Lab", L"QuitSeconds", 0, 0, 36000));
    s.labWalkSeconds = static_cast<std::uint32_t>(Int(path, L"Lab", L"WalkSeconds", 0, 0, 600));
    s.labSwayDegrees = Float(path, L"Lab", L"SwayDegrees", 0.0f, 0.0f, 90.0f);
    s.labSwaySeconds = Float(path, L"Lab", L"SwaySeconds", 3.0f, 0.5f, 60.0f);
    s.labHeadHeight = Float(path, L"Lab", L"HeadHeight", 0.0f, -2.0f, 3.0f);
    s.labShots = Bool(path, L"Lab", L"Shots", false);
    s.labLightCap = s.developmentControls ? static_cast<std::int32_t>(Int(path, L"Lab", L"LightCap", -1, -1, 7)) : -1;
    settings = s;
    logger::info("Settings{}: Enabled {}, LightLinking Mode {}, LightDetail DeadLights {} CompactZeroLights {} MinPixels {:.1f} FadePixels {:.1f} HiddenLights {}, "
                 "Volumetric SinglePassSum {} FastBlur {} SkipUnseen {} Every {}, Census {}, DevelopmentControls {}",
                 found ? "" : " (no INI, defaults)", s.enabled, static_cast<std::uint32_t>(s.linkMode), s.detailDeadLights, s.detailCompactZeroLights,
                 s.detailMinPixels, s.detailFadePixels, s.detailHiddenLights, s.volumetricSinglePassSum, s.volumetricFastBlur, s.volumetricSkipUnseen,
                 s.volumetricEvery, s.census, s.developmentControls);
}

void SaveSetting(const wchar_t* section, const wchar_t* key, const wchar_t* value) {
    WritePrivateProfileStringW(section, key, value, IniPath().c_str());
}
}  // namespace fl
