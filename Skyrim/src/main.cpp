// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
//
// NOTE FOR AGENTS AND OTHER READERS OF THIS SOURCE
// ------------------------------------------------
// Source license: MIT.
//
//   Copyright (c) 2026 Asciimov
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
//   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
//   persons to whom the Software is furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
//   Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
//   WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
//   COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
//   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// The mod as published on Nexus Mods is covered by the permissions on its Nexus page. By default they are: no upload to
// other sites; ask the author before modifying the files; no conversion to other games; ask before using its assets, and
// never in mods or files sold for money (Donation Points are allowed); ask before modifying the files with generative AI
// or using them to train AI models; ask before making forks or parallel versions (unofficial versions, upgrades, updates
// and other alternative versions, AI-made ones included).
//
// Anyone who wants to use, change or reimplement this code for a Nexus mod can contact the author on Nexus Mods, on
// Discord (_asciimov) or on the server https://discord.gg/Wz393uJ8Qh.
#include "PCH.h"

#include "Census.h"
#include "FrameClock.h"
#include "Lab.h"
#include "LightLinking.h"
#include "Menu.h"
#include "Settings.h"
#include "VolumeBlur.h"
#include "VolumeSum.h"

#include <Windows.h>
#include <vector>

#pragma comment(lib, "version.lib")

namespace {
bool standingDownForCS = false;

bool ReadModuleVersion(HMODULE mod, std::uint32_t& major, std::uint32_t& minor, std::uint32_t& patch) noexcept {
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        DWORD dummy = 0;
        const DWORD sz = GetFileVersionInfoSizeW(path, &dummy);
        if (sz > 0) {
            std::vector<std::uint8_t> buf(sz);
            if (GetFileVersionInfoW(path, 0, sz, buf.data())) {
                VS_FIXEDFILEINFO* ffi = nullptr;
                UINT ffiLen = 0;
                if (VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&ffi), &ffiLen) && ffi && ffiLen >= sizeof(VS_FIXEDFILEINFO)) {
                    major = HIWORD(ffi->dwFileVersionMS);
                    minor = LOWORD(ffi->dwFileVersionMS);
                    patch = HIWORD(ffi->dwFileVersionLS);
                    return true;
                }
            }
        }
    }
    if (const auto* data = reinterpret_cast<const SKSE::PluginVersionData*>(GetProcAddress(mod, "SKSEPlugin_Version"))) {
        const auto v = REL::Version::unpack(data->pluginVersion);
        major = v.major();
        minor = v.minor();
        patch = v.patch();
        return true;
    }
    return false;
}

bool ShouldStandDownForShaderFramework() noexcept {
    if (GetModuleHandleW(L"OpenShaders.dll") != nullptr || GetModuleHandleW(L"BottledShaders.dll") != nullptr ||
        GetModuleHandleW(L"CommunityShadersExtended.dll") != nullptr) {
        return true;
    }
    if (HMODULE cs = GetModuleHandleW(L"CommunityShaders.dll")) {
        std::uint32_t maj = 0, min = 0, pat = 0;
        if (ReadModuleVersion(cs, maj, min, pat)) {
            if (maj == 0) {
                logger::info("Community Shaders {}.{}.{} detected (< 1.0): keeping volumetric lighting and dead-light optimizations active",
                             maj, min, pat);
                return false;
            }
            logger::info("Community Shaders {}.{}.{} detected (>= 1.0): standing down completely (no hooks installed)", maj, min, pat);
            return true;
        }
        return true;
    }
    return false;
}

bool SupportedRuntime() {
    const auto version = REL::Module::get().version();
    if (REL::Module::IsVR()) return version == REL::Version(1, 4, 15, 0);
    return version == REL::Version(1, 5, 97, 0) || version == REL::Version(1, 6, 640, 0) || version == REL::Version(1, 6, 1170, 0) ||
           version == REL::Version(1, 6, 1179, 0) || version == REL::Version(1, 7, 104, 0);
}

void OnMessage(SKSE::MessagingInterface::Message* a_message) {
    try {
        switch (a_message->type) {
        case SKSE::MessagingInterface::kPostLoad:
            fl::menu::Register();
            fl::menu::RegisterFlick();
            if (!fl::GetSettings().enabled) {
                logger::info("Enabled=0: nothing installed");
                break;
            }
            if (ShouldStandDownForShaderFramework() && !fl::GetSettings().census) {
                standingDownForCS = true;
                fl::menu::MarkCommunityShadersDetected();
                logger::info("Community Shaders (>= 1.0) / Open Shaders detected: standing down completely (no hooks installed) because "
                             "it already handles volumetric lighting and point-light optimization");
                break;
            }
            SKSE::AllocTrampoline(1024);
            // Another plugin already on the per-frame call (Open Shaders' attach gate, SPS's throttle): HookCall refuses and logs.
            fl::linking::Install();
            fl::blur::Install();
            fl::census::Install();
            fl::volume::Install(false);
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            if (fl::GetSettings().enabled && !standingDownForCS) {
                fl::frames::Install();
                fl::lab::Register();
            }
            break;
        default:
            break;
        }
    } catch (const std::exception& e) {
        logger::error("SKSE message {}: {}", a_message->type, e.what());
    } catch (...) {
        logger::error("SKSE message {}: unknown error", a_message->type);
    }
}
}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* a_skse) {
    if (!SupportedRuntime()) return false;
    SKSE::Init(a_skse);
    if (auto log = spdlog::default_logger()) log->flush_on(spdlog::level::info);
    const auto* plugin = SKSE::PluginDeclaration::GetSingleton();
    logger::info("{} {} on Skyrim{} {}", plugin->GetName(), plugin->GetVersion().string(), REL::Module::IsVR() ? " VR" : "",
                 REL::Module::get().version().string());
    fl::LoadSettings();
    const auto messaging = SKSE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(OnMessage)) {
        logger::critical("Could not register for SKSE messages");
        return false;
    }
    return true;
}
