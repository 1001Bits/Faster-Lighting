// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Godrays.h"

#include "GpuTimer.h"
#include "Patch.h"
#include "Settings.h"

#include <chrono>

namespace fl::godrays {
namespace {
using Fn = std::uintptr_t (*)(void*, void*, void*, void*);

struct Call {
    std::uintptr_t site{}, target{};
};

struct Sites {
    REL::Version version;
    Call beginAccum;               // NVGodrays::BeginAccumulation in DeferredLightsImpl
    Call setupDepth;               // NVGodrays::SetupDepthPass in DeferredLightsImpl
    Call depthGeomGroup;           // BSShaderAccumulator::RenderGeometryGroup(0x16) right after SetupDepthPass
    std::array<Call, 2> renderVol; // NVGodrays::RenderVolume (sun/shadow godray casters)
    Call endAccum;                 // NVGodrays::EndAccumulation in DeferredLightsImpl
    Call applyLighting;            // NVGodrays::ApplyLighting in Render_PreUI
};

// Verified from Combined Ghidra (read-only). NG/AE/VR filled in as mapped.
constexpr std::array<Sites, 6> kSites{{
    {REL::Version{1, 10, 163, 0},
     {0x2852A31, 0x28785D0}, {0x2852A36, 0x2878DC0}, {0x2852A49, 0x282F110},
     {{{0x285389C, 0x2878FE0}, {0x28557E5, 0x2878FE0}}},
     {0x2855D1E, 0x287A450}, {0x28576BA, 0x287A480}},
    {REL::Version{1, 10, 984, 0},
     {0x2097EA0, 0x20BB880}, {0x2097EA5, 0x20BBE90}, {0x2097EB8, 0x2079DB0},
     {{{0x2098C0C, 0x20BC0B0}, {0x209AB61, 0x20BC0B0}}},
     {0x209B049, 0x20BD3F0}, {0x209D01B, 0x20BD420}},
    {REL::Version{1, 11, 191, 0},
     {0x21ED530, 0x2210F10}, {0x21ED535, 0x2211520}, {0x21ED548, 0x21CF440},
     {{{0x21EE29C, 0x2211740}, {0x21F01F1, 0x2211740}}},
     {0x21F06D9, 0x2212A80}, {0x21F26AB, 0x2212AB0}},
    {REL::Version{1, 11, 221, 0},
     {0x21ED610, 0x2210FF0}, {0x21ED615, 0x2211600}, {0x21ED628, 0x21CF520},
     {{{0x21EE37C, 0x2211820}, {0x21F02D1, 0x2211820}}},
     {0x21F07B9, 0x2212B60}, {0x21F278B, 0x2212B90}},
    {REL::Version{1, 11, 240, 0},
     {0x21F5040, 0x2218A20}, {0x21F5045, 0x2219030}, {0x21F5058, 0x21D6F50},
     {{{0x21F5DAC, 0x2219250}, {0x21F7D01, 0x2219250}}},
     {0x21F81E9, 0x221A590}, {0x21FA1BB, 0x221A5C0}},
    {REL::Version{1, 2, 72, 0}, {}, {}, {}, {}, {}, {}},
}};

const Sites* SitesFor(REL::Version v) noexcept {
    for (const auto& s : kSites)
        if (s.version == v) return &s;
    return nullptr;
}

Fn origBegin = nullptr, origSetupDepth = nullptr, origDepthGeom = nullptr, origRenderVol = nullptr, origEnd = nullptr, origApply = nullptr;
bool installed = false;
bool canSkip = false;
std::atomic<std::uint32_t> updateEveryN{1};
std::atomic<std::uint64_t> renderedCount{0};
std::atomic<std::uint64_t> reusedCount{0};

// Render-thread state
bool haveValidVolume = false;
bool skipThisFrame = false;
bool renderedVolumeThisFrame = false;
std::uint32_t skipStep = 0;
std::chrono::steady_clock::time_point lastCallTime{};
bool haveCallTime = false;
float lastCamX = 0.0f, lastCamY = 0.0f, lastCamZ = 0.0f;

std::uintptr_t BeginAccumThunk(void* camera, void* rtIdx, void* dsIdx, void* mediumSettings) {
    fl::PollMcmChanges();
    const std::uint32_t n = canSkip ? updateEveryN.load(std::memory_order_relaxed) : 1u;
    const auto now = std::chrono::steady_clock::now();
    const bool frameGap = !haveCallTime || (now - lastCallTime) > std::chrono::milliseconds(250);
    lastCallTime = now;
    haveCallTime = true;
    bool movedFar = false;
    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
    if (camera) {
        const auto* bytes = static_cast<const std::uint8_t*>(camera);
        cx = *reinterpret_cast<const float*>(bytes + 0xA0);
        cy = *reinterpret_cast<const float*>(bytes + 0xA4);
        cz = *reinterpret_cast<const float*>(bytes + 0xA8);
        const float dx = cx - lastCamX, dy = cy - lastCamY, dz = cz - lastCamZ;
        movedFar = (dx * dx + dy * dy + dz * dz) > (500.0f * 500.0f);
    }

    if (n > 1u && haveValidVolume && !movedFar && !frameGap) {
        skipStep = (skipStep + 1u) % n;
        skipThisFrame = (skipStep != 0u);
    } else {
        skipStep = 0u;
        skipThisFrame = false;
    }

    if (skipThisFrame) {
        reusedCount.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    lastCamX = cx;
    lastCamY = cy;
    lastCamZ = cz;
    renderedVolumeThisFrame = false;
    renderedCount.fetch_add(1, std::memory_order_relaxed);

    gpu::Begin(gpu::Span::GodraysAccum);
    const auto r = origBegin(camera, rtIdx, dsIdx, mediumSettings);
    gpu::End(gpu::Span::GodraysAccum);
    return r;
}

std::uintptr_t SetupDepthThunk(void* a, void* b, void* c, void* d) {
    if (skipThisFrame) return 0;
    gpu::Begin(gpu::Span::GodraysAccum);
    const auto r = origSetupDepth(a, b, c, d);
    gpu::End(gpu::Span::GodraysAccum);
    return r;
}

std::uintptr_t DepthGeomThunk(void* a, void* b, void* c, void* d) {
    if (skipThisFrame) return 0;
    gpu::Begin(gpu::Span::GodraysAccum);
    const auto r = origDepthGeom(a, b, c, d);
    gpu::End(gpu::Span::GodraysAccum);
    return r;
}

std::uintptr_t RenderVolThunk(void* a, void* b, void* c, void* d) {
    if (skipThisFrame) return 0;
    renderedVolumeThisFrame = true;
    gpu::Begin(gpu::Span::GodraysAccum);
    const auto r = origRenderVol(a, b, c, d);
    gpu::End(gpu::Span::GodraysAccum);
    return r;
}

std::uintptr_t EndAccumThunk(void* a, void* b, void* c, void* d) {
    if (skipThisFrame) return 0;
    gpu::Begin(gpu::Span::GodraysAccum);
    const auto r = origEnd(a, b, c, d);
    gpu::End(gpu::Span::GodraysAccum);
    haveValidVolume = renderedVolumeThisFrame;
    return r;
}

std::uintptr_t ApplyLightingThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::GodraysApply);
    const auto r = origApply(a, b, c, d);
    gpu::End(gpu::Span::GodraysApply);
    return r;
}
}  // namespace

bool Install() {
    const auto version = REL::Module::get().version();
    const auto* sites = SitesFor(version);
    if (!sites) return false;
    const auto base = REL::Module::get().base();

    if (sites->beginAccum.site)
        origBegin = reinterpret_cast<Fn>(patch::HookCall("Godrays: begin", base + sites->beginAccum.site,
                                                         base + sites->beginAccum.target, reinterpret_cast<const void*>(&BeginAccumThunk)));
    if (sites->setupDepth.site)
        origSetupDepth = reinterpret_cast<Fn>(patch::HookCall("Godrays: setup depth", base + sites->setupDepth.site,
                                                              base + sites->setupDepth.target, reinterpret_cast<const void*>(&SetupDepthThunk)));
    if (sites->depthGeomGroup.site)
        origDepthGeom = reinterpret_cast<Fn>(patch::HookCall("Godrays: depth geom", base + sites->depthGeomGroup.site,
                                                             base + sites->depthGeomGroup.target, reinterpret_cast<const void*>(&DepthGeomThunk)));
    for (const auto& call : sites->renderVol)
        if (call.site)
            if (const auto orig = patch::HookCall("Godrays: volume", base + call.site, base + call.target, reinterpret_cast<const void*>(&RenderVolThunk)))
                origRenderVol = reinterpret_cast<Fn>(orig);
    if (sites->endAccum.site)
        origEnd = reinterpret_cast<Fn>(patch::HookCall("Godrays: end", base + sites->endAccum.site,
                                                       base + sites->endAccum.target, reinterpret_cast<const void*>(&EndAccumThunk)));
    if (sites->applyLighting.site && GetSettings().census)
        origApply = reinterpret_cast<Fn>(patch::HookCall("Godrays: apply", base + sites->applyLighting.site,
                                                         base + sites->applyLighting.target, reinterpret_cast<const void*>(&ApplyLightingThunk)));

    canSkip = origBegin && origSetupDepth && origDepthGeom && origRenderVol && origEnd;
    updateEveryN.store(GetSettings().godraysUpdateEveryNthFrame, std::memory_order_relaxed);
    installed = origRenderVol != nullptr || origApply != nullptr;
    logger::info("Godrays: installed={} canSkip={} UpdateEveryNthFrame={}", installed, canSkip, updateEveryN.load(std::memory_order_relaxed));
    return installed;
}

bool Installed() noexcept { return installed; }
void SetUpdateEveryNthFrame(std::uint32_t n) noexcept { updateEveryN.store(std::clamp(n, 1u, 4u), std::memory_order_relaxed); }
std::uint32_t UpdateEveryNthFrame() noexcept { return updateEveryN.load(std::memory_order_relaxed); }
Stats TakeStats() noexcept { return {renderedCount.exchange(0, std::memory_order_relaxed), reusedCount.exchange(0, std::memory_order_relaxed)}; }
}  // namespace fl::godrays
