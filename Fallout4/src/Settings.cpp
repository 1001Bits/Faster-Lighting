// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Settings.h"

#include "Godrays.h"
#include "SAOBlur.h"
#include "TiledLighting.h"

#include <Windows.h>

namespace fl {
namespace {
Settings settings;
HANDLE mcmWatchHandle = INVALID_HANDLE_VALUE;
FILETIME lastMcmWriteTime{};
bool haveMcmWriteTime = false;
std::atomic<std::uint32_t> pollCounter{0};

std::filesystem::path DataDir() {
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&DataDir), &self) && self) {
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(self, path, MAX_PATH)) {
            // <Data>\F4SE\Plugins\FasterLighting.dll -> <Data>
            return std::filesystem::path(path).parent_path().parent_path().parent_path();
        }
    }
    return std::filesystem::current_path() / L"Data";
}

std::wstring IniPath() {
    return (DataDir() / L"F4SE" / L"Plugins" / L"FasterLighting.ini").wstring();
}

std::wstring McmSettingsPath() {
    return (DataDir() / L"MCM" / L"Settings" / L"FasterLighting.ini").wstring();
}

long Int(const std::wstring& path, const wchar_t* section, const wchar_t* key, long fallback, long low, long high) {
    wchar_t buffer[64]{};
    GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    if (!buffer[0]) return fallback;
    wchar_t* end = nullptr;
    const long value = std::wcstol(buffer, &end, 10);
    return end == buffer ? fallback : std::clamp(value, low, high);
}

bool HasKey(const std::wstring& path, const wchar_t* section, const wchar_t* key) {
    wchar_t buffer[64]{};
    return GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str()) > 0;
}

bool Bool(const std::wstring& path, const wchar_t* section, const wchar_t* key, bool fallback) {
    return Int(path, section, key, fallback ? 1 : 0, 0, 1) != 0;
}

std::string Str(const std::wstring& path, const wchar_t* section, const wchar_t* key, const char* fallback) {
    wchar_t buffer[64]{};
    GetPrivateProfileStringW(section, key, L"", buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    if (!buffer[0]) return fallback;
    std::string out;
    for (wchar_t c : std::wstring_view(buffer))
        if (c < 128) out.push_back(static_cast<char>(c));
    return out.empty() ? std::string(fallback) : out;
}

bool GetWriteTime(const std::wstring& path, FILETIME& out) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    out = data.ftLastWriteTime;
    return true;
}

bool OverlayMcmSettings(Settings& s) {
    const auto mcmPath = McmSettingsPath();
    FILETIME ft{};
    if (!GetWriteTime(mcmPath, ft)) return false;
    lastMcmWriteTime = ft;
    haveMcmWriteTime = true;
    bool applied = false;
    if (HasKey(mcmPath, L"General", L"bEnabled")) {
        s.runtimeEnabled = Bool(mcmPath, L"General", L"bEnabled", s.runtimeEnabled);
        applied = true;
    }
    if (HasKey(mcmPath, L"TiledLighting", L"bFusedPass")) {
        s.fusedTiledLighting = Bool(mcmPath, L"TiledLighting", L"bFusedPass", s.fusedTiledLighting);
        applied = true;
    }
    if (HasKey(mcmPath, L"AmbientOcclusion", L"bFastBlur")) {
        s.fastSAOBlur = Bool(mcmPath, L"AmbientOcclusion", L"bFastBlur", s.fastSAOBlur);
        applied = true;
    }
    if (HasKey(mcmPath, L"Volumetric", L"bEveryOtherFrame")) {
        const bool everyOther = Bool(mcmPath, L"Volumetric", L"bEveryOtherFrame", s.godraysUpdateEveryNthFrame > 1);
        s.godraysUpdateEveryNthFrame = everyOther ? 2u : 1u;
        applied = true;
    }
    return applied;
}
}  // namespace

const Settings& GetSettings() noexcept { return settings; }
Settings& MutableSettings() noexcept { return settings; }

void LoadSettings() {
    const auto path = IniPath();
    const bool found = std::filesystem::exists(path);
    Settings s{};
    s.enabled = Bool(path, L"General", L"Enabled", s.enabled);
    s.runtimeEnabled = s.enabled;
    s.diagnostics = Bool(path, L"General", L"Diagnostics", s.diagnostics);
    s.reportSeconds = static_cast<std::uint32_t>(Int(path, L"General", L"ReportSeconds", 60, 5, 3600));
    s.census = Bool(path, L"Census", L"Enabled", s.census);
    s.censusGpuTimer = Bool(path, L"Census", L"GpuTimer", s.censusGpuTimer);
    s.fusedTiledLighting = Bool(path, L"TiledLighting", L"FusedPass", s.fusedTiledLighting);
    s.fastSAOBlur = Bool(path, L"AmbientOcclusion", L"FastBlur", s.fastSAOBlur);
    s.godraysUpdateEveryNthFrame = static_cast<std::uint32_t>(Int(path, L"Volumetric", L"UpdateEveryNthFrame", 2, 1, 4));
    s.developmentControls = Bool(path, L"Lab", L"DevelopmentControls", s.developmentControls);
    s.labTogglePart = Str(path, L"Lab", L"TogglePart", "all");
    const bool mcmLoaded = OverlayMcmSettings(s);
    settings = s;
    logger::info("Settings{}{}: Enabled {} (live {}), FusedTiled {}, FastSAOBlur {}, GodraysEvery {}, Census {}",
                 found ? "" : " (no INI, defaults)", mcmLoaded ? " + MCM" : "", s.enabled, s.runtimeEnabled,
                 s.fusedTiledLighting, s.fastSAOBlur, s.godraysUpdateEveryNthFrame, s.census);
}

void ApplyLiveSettings() noexcept {
    const bool on = settings.runtimeEnabled;
    tiled::SetEnabled(on && settings.fusedTiledLighting);
    saoblur::SetEnabled(on && settings.fastSAOBlur);
    godrays::SetUpdateEveryNthFrame(on ? settings.godraysUpdateEveryNthFrame : 1u);
}

bool SaveSettings() {
    const auto path = IniPath();
    const auto writeInt = [](const std::wstring& file, const wchar_t* sec, const wchar_t* key, int val) {
        const auto s = std::to_wstring(val);
        return WritePrivateProfileStringW(sec, key, s.c_str(), file.c_str()) != 0;
    };
    bool ok = true;
    ok &= writeInt(path, L"TiledLighting", L"FusedPass", settings.fusedTiledLighting ? 1 : 0);
    ok &= writeInt(path, L"AmbientOcclusion", L"FastBlur", settings.fastSAOBlur ? 1 : 0);
    ok &= writeInt(path, L"Volumetric", L"UpdateEveryNthFrame", static_cast<int>(settings.godraysUpdateEveryNthFrame));

    const auto mcmPath = McmSettingsPath();
    if (std::filesystem::exists(mcmPath) || GetModuleHandleW(L"mcm.dll") != nullptr) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(mcmPath).parent_path(), ec);
        writeInt(mcmPath, L"General", L"bEnabled", settings.runtimeEnabled ? 1 : 0);
        writeInt(mcmPath, L"TiledLighting", L"bFusedPass", settings.fusedTiledLighting ? 1 : 0);
        writeInt(mcmPath, L"AmbientOcclusion", L"bFastBlur", settings.fastSAOBlur ? 1 : 0);
        writeInt(mcmPath, L"Volumetric", L"bEveryOtherFrame", settings.godraysUpdateEveryNthFrame > 1 ? 1 : 0);
        FILETIME ft{};
        if (GetWriteTime(mcmPath, ft)) {
            lastMcmWriteTime = ft;
            haveMcmWriteTime = true;
        }
    }
    return ok;
}

void InstallMcmWatcher() noexcept {
    if (mcmWatchHandle != INVALID_HANDLE_VALUE) return;
    if (!GetModuleHandleW(L"mcm.dll") && !GetModuleHandleW(L"mcm_vr.dll") && !GetModuleHandleW(L"F4SEMenuFramework.dll")) return;
    const auto mcmDir = DataDir() / L"MCM";
    std::error_code ec;
    if (!std::filesystem::exists(mcmDir, ec)) return;
    mcmWatchHandle = FindFirstChangeNotificationW(mcmDir.c_str(), TRUE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (mcmWatchHandle != INVALID_HANDLE_VALUE) {
        logger::info("MCM watcher installed on Data\\MCM");
    }
}

void PollMcmChanges() noexcept {
    if (mcmWatchHandle == INVALID_HANDLE_VALUE) return;
    if ((pollCounter.fetch_add(1, std::memory_order_relaxed) & 63u) != 0u) return;
    if (WaitForSingleObject(mcmWatchHandle, 0) != WAIT_OBJECT_0) return;
    FindNextChangeNotification(mcmWatchHandle);

    FILETIME ft{};
    if (!GetWriteTime(McmSettingsPath(), ft)) return;
    if (haveMcmWriteTime && ft.dwLowDateTime == lastMcmWriteTime.dwLowDateTime && ft.dwHighDateTime == lastMcmWriteTime.dwHighDateTime) {
        return;
    }
    if (OverlayMcmSettings(settings)) {
        ApplyLiveSettings();
        logger::info("MCM settings updated live: Enabled={}, FusedTiled={}, FastSAOBlur={}, GodraysEvery={}",
                     settings.runtimeEnabled, tiled::Enabled(), saoblur::Enabled(), godrays::UpdateEveryNthFrame());
    }
}
}  // namespace fl
