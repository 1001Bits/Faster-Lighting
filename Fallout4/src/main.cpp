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
#include "Godrays.h"
#include "Menu.h"
#include "SAOBlur.h"
#include "Settings.h"
#include "TiledLighting.h"

#include <Windows.h>

namespace {
// One version for F4SEPlugin_Query (read by the 1.10.163 extender) and F4SEPlugin_Version (read by the later ones).
constexpr REL::Version kPluginVersion{1, 0, 2, 0};

const wchar_t* DetectShaderFramework() noexcept {
    static constexpr const wchar_t* kMods[] = {
        L"FO4CommunityShaders.dll",
        L"F4CS.dll",
        L"F4FS.dll",
        L"CommunityShaders.dll",
        L"FusionShaders.dll",
        L"FusionShadersFO4.dll",
        L"OpenShaders.dll",
        L"BottledShaders.dll",
        L"CommunityShadersExtended.dll",
    };
    for (const auto* name : kMods) {
        if (GetModuleHandleW(name)) return name;
    }
    return nullptr;
}

bool SupportedRuntime(const REL::Version& version) noexcept {
    return version == REL::Version{1, 10, 163, 0} || version == REL::Version{1, 10, 984, 0} || version == REL::Version{1, 11, 191, 0} ||
           version == REL::Version{1, 11, 221, 0} || version == REL::Version{1, 11, 240, 0} || version == REL::Version{1, 2, 72, 0};
}

void Message(F4SE::MessagingInterface::Message* message) {
    if (!message) return;
    try {
        switch (message->type) {
        case F4SE::MessagingInterface::kPostPostLoad:
            if (!fl::GetSettings().enabled) {
                logger::info("Enabled=0: nothing installed");
                break;
            }
            F4SE::AllocTrampoline(1024);
            if (const auto* framework = DetectShaderFramework()) {
                std::string narrow;
                for (const wchar_t* p = framework; *p; ++p) narrow.push_back(static_cast<char>(*p));
                logger::info("{} detected: standing down TiledLighting and SAOBlur; keeping alternating-frame Godrays active", narrow);
            } else {
                fl::tiled::Install();
                fl::saoblur::Install();
            }
            fl::godrays::Install();
            fl::ApplyLiveSettings();
            fl::census::Install();
            fl::menu::Install();
            break;
        case F4SE::MessagingInterface::kGameDataReady:
            if (fl::GetSettings().enabled) {
                fl::tiled::OnGameDataReady();
                fl::InstallMcmWatcher();
                if (fl::GetSettings().census || fl::GetSettings().developmentControls) {
                    fl::frames::Install();
                }
            }
            break;
        default:
            break;
        }
    } catch (const std::exception& e) {
        logger::error("F4SE message {}: {}", message->type, e.what());
    } catch (...) {
        logger::error("F4SE message {}: unknown error", message->type);
    }
}
}  // namespace

extern "C" __declspec(dllexport) bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* extender, F4SE::PluginInfo* info) {
    if (!extender || !info) return false;
    info->infoVersion = F4SE::PluginInfo::kVersion;
    info->name = "FasterLighting";
    info->version = kPluginVersion.pack();
    return !extender->IsEditor();
}

extern "C" __declspec(dllexport) bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* extender) {
    if (!extender) return false;
    const auto version = REL::Module::get().version();
    if (!SupportedRuntime(version)) return false;
    F4SE::Init(extender, false);
    auto directory = F4SE::log::log_directory();
    if (!directory) return false;
    auto log = std::make_shared<spdlog::logger>("FL", std::make_shared<spdlog::sinks::basic_file_sink_mt>((*directory / "FasterLighting.log").string(), true));
    spdlog::set_default_logger(log);
    spdlog::set_pattern("[%H:%M:%S.%e] [%l] %v");
    spdlog::flush_on(spdlog::level::info);
    logger::info("Faster Lighting {}.{}.{} on Fallout 4 {}", kPluginVersion.major(), kPluginVersion.minor(), kPluginVersion.patch(),
                 version.string("."sv));
    fl::LoadSettings();
    auto* messages = F4SE::GetMessagingInterface();
    return messages && messages->RegisterListener(Message);
}

F4SE_EXPORT auto F4SEPlugin_Version = []() noexcept {
    F4SE::PluginVersionData data{};
    data.PluginName("FasterLighting"sv);
    data.PluginVersion(kPluginVersion);
    data.AuthorName("Asciimov"sv);
    data.UsesAddressLibrary(true);
    data.UsesSigScanning(false);
    data.IsLayoutDependent(true);
    data.HasNoStructUse(false);
    data.CompatibleVersions({REL::Version{1, 10, 163, 0}, REL::Version{1, 10, 984, 0}, REL::Version{1, 11, 191, 0}, REL::Version{1, 11, 221, 0},
                             REL::Version{1, 11, 240, 0}, REL::Version{1, 2, 72, 0}});
    return data;
}();
