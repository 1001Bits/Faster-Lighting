// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Census.h"

#include "FrameClock.h"
#include "Godrays.h"
#include "GpuTimer.h"
#include "Patch.h"
#include "SAOBlur.h"
#include "Settings.h"
#include "TiledLighting.h"

namespace fl::census {
namespace {
using Fn = std::uintptr_t (*)(void*, void*, void*, void*);

struct Call {
    std::uintptr_t site{}, target{};
};

struct Sites {
    REL::Version version;
    Call lightPass;                    // DrawWorld::DeferredLightsImpl
    Call frustumCull;                  // BSLight::TestFrustumCull
    std::uint32_t frustumCullOffset;   // BSLight cull state offset (+0x18)
    Call sunShadowMap;                 // BSShadowDirectionalLight::Render -> RenderShadowMap
    std::array<Call, 2> lampShadowMap; // Frustum / Parabolic -> RenderShadowMap
    Call saoPass;                      // DrawWorld::ImagespaceSAO
    Call hbaoPass;                     // DrawWorld::NvidiaHBAO
    Call compositePass;                // DrawWorld::DeferredComposite
};

constexpr std::array<Sites, 5> kSites{{
    {REL::Version{1, 10, 163, 0}, {0x285763F, 0x28529B0}, {0x2813D4C, 0x285ACB0}, 0x18,
     {0x28CA758, 0x28C9800}, {{{0, 0}, {0x28DB788, 0x28C9800}}},
     {0x285760E, 0x2851540}, {0x285763A, 0x2851220}, {0x2857644, 0x2855E60}},
    {REL::Version{1, 10, 984, 0}, {0x209CE8C, 0x2097E30}, {0x2062F2A, 0x20A0190}, 0x18,
     {0x20F3278, 0x20F2400}, {{{0, 0}, {0x21142C4, 0x20F2400}}},
     {0x209CE5B, 0x2096F90}, {0x209CE87, 0x2096CE0}, {0x209CE91, 0x209B100}},
    {REL::Version{1, 11, 191, 0}, {0x21F251C, 0x21ED4C0}, {0x21B85BA, 0x21F5820}, 0x18,
     {0x2248878, 0x2247A00}, {{{0, 0}, {0x22698C4, 0x2247A00}}},
     {0x21F24EB, 0x21EC620}, {0x21F2517, 0x21EC370}, {0x21F2521, 0x21F0790}},
    {REL::Version{1, 11, 221, 0}, {0x21F25FC, 0x21ED5A0}, {0x21B869A, 0x21F5900}, 0x18,
     {0x2248958, 0x2247AE0}, {{{0, 0}, {0x22699A4, 0x2247AE0}}},
     {0x21F25CB, 0x21EC700}, {0x21F25F7, 0x21EC450}, {0x21F2601, 0x21F0870}},
    {REL::Version{1, 11, 240, 0}, {0x21FA02C, 0x21F4FD0}, {0x21C00CA, 0x21FD330}, 0x18,
     {0x2250388, 0x224F510}, {{{0, 0}, {0x22713D4, 0x224F510}}},
     {0x21F9FFB, 0x21F4130}, {0x21FA027, 0x21F3E80}, {0x21FA031, 0x21F82A0}},
}};

const Sites* SitesFor(REL::Version version) noexcept {
    for (const auto& s : kSites)
        if (s.version == version) return &s;
    return nullptr;
}

Fn originalLightPass = nullptr, originalFrustumCull = nullptr, originalShadowMap = nullptr,
   originalSAO = nullptr, originalHBAO = nullptr, originalComposite = nullptr;
std::uint32_t cullOffset = 0;
bool installed = false;

struct AtomicCounts {
    std::atomic<std::uint64_t> frames{}, tested{}, culled{}, tiled{}, raster{}, fadedOut{};
    std::atomic<std::uint64_t> countedFrame{~0ull};
};
AtomicCounts counts{};
std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();

std::uintptr_t LightPassThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Lights);
    const auto result = originalLightPass(a, b, c, d);
    gpu::End(gpu::Span::Lights);
    return result;
}

std::uintptr_t SunShadowThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Sun);
    const auto result = originalShadowMap(a, b, c, d);
    gpu::End(gpu::Span::Sun);
    return result;
}

std::uintptr_t LampShadowThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Shadow);
    const auto result = originalShadowMap(a, b, c, d);
    gpu::End(gpu::Span::Shadow);
    return result;
}

std::uintptr_t SAOThunk(void* a, void* b, void* c, void* d) {
    saoblur::SetInSAOPass(true);
    gpu::Begin(gpu::Span::SAO);
    const auto result = originalSAO(a, b, c, d);
    gpu::End(gpu::Span::SAO);
    saoblur::SetInSAOPass(false);
    return result;
}

std::uintptr_t HBAOThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::HBAO);
    const auto result = originalHBAO(a, b, c, d);
    gpu::End(gpu::Span::HBAO);
    return result;
}

std::uintptr_t CompositeThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Composite);
    const auto result = originalComposite(a, b, c, d);
    gpu::End(gpu::Span::Composite);
    return result;
}

std::uintptr_t FrustumCullThunk(void* light, void* b, void* c, void* d) {
    const std::uint32_t before = light && cullOffset ? *reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(light) + cullOffset) : 0;
    const auto result = originalFrustumCull(light, b, c, d);
    if (light && cullOffset) {
        const auto frame = frames::Count();
        auto prev = counts.countedFrame.load(std::memory_order_relaxed);
        if (prev != frame && counts.countedFrame.compare_exchange_strong(prev, frame, std::memory_order_relaxed))
            counts.frames.fetch_add(1, std::memory_order_relaxed);
        counts.tested.fetch_add(1, std::memory_order_relaxed);
        const auto* bytes = static_cast<const std::uint8_t*>(light);
        const float dimmer = *reinterpret_cast<const float*>(bytes + 0x10);
        const auto* niLight = *reinterpret_cast<const std::uint8_t* const*>(bytes + 0xB8);
        const float factor = niLight ? *reinterpret_cast<const float*>(niLight + 0x144) : 1.0f;
        if ((result & 0xFF) != 0xFF && (dimmer == 0.0f || factor == 0.0f)) counts.fadedOut.fetch_add(1, std::memory_order_relaxed);
        if ((result & 0xFF) == 0xFF) counts.culled.fetch_add(1, std::memory_order_relaxed);
        else if (before == 254) counts.tiled.fetch_add(1, std::memory_order_relaxed);
        else counts.raster.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

void Report() {
    const auto take = [](std::atomic<std::uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
    const auto frames = take(counts.frames), tested = take(counts.tested), culled = take(counts.culled), tiled = take(counts.tiled),
               raster = take(counts.raster), fadedOut = take(counts.fadedOut);
    const auto tiledDispatches = tiled::TakeDispatches();
    const auto saoBlurDispatches = saoblur::TakeDispatches();
    const auto grStats = godrays::TakeStats();
    const auto g = gpu::Take();
    const double f = frames ? static_cast<double>(frames) : 1.0;
    using S = gpu::Span;
    const auto ms = [&](S s) { return g.ms[static_cast<std::size_t>(s)]; };
    const double tiledTotal = ms(S::TiledDepth) + ms(S::TiledCull) + ms(S::TiledShade);
    const double godraysTotal = ms(S::GodraysAccum) + ms(S::GodraysApply);
    const double lightsRest = ms(S::Lights) - ms(S::Sun) - ms(S::Shadow) - tiledTotal - ms(S::GodraysAccum);
    logger::info("Census: lights tested {:.1f}/frame, culled {:.1f}, tiled {:.1f}, raster {:.1f} (fadedOut {:.2f}); frame {:.2f} ms, busy {:.2f} ms ({} timed, {} untimed)",
                 tested / f, culled / f, tiled / f, raster / f, fadedOut / f, g.frameMs, g.busyMs, g.frames, g.untimed);
    logger::info("Census GPU lights (ms/f): DeferredLights {:.3f} [Tiled {:.3f} (depth {:.3f}, cull {:.3f}, shade {:.3f}, {:.1f} disp/f, fused={}), Sun {:.3f}, Lamps {:.3f}, GodrayAccum {:.3f}, Rest {:.3f}]",
                 ms(S::Lights), tiledTotal, ms(S::TiledDepth), ms(S::TiledCull), ms(S::TiledShade), tiledDispatches / f,
                 tiled::Enabled() ? 1 : 0, ms(S::Sun), ms(S::Shadow), ms(S::GodraysAccum), lightsRest);
    logger::info("Census GPU extra (ms/f): GodraysTotal {:.3f} (accum {:.3f}, apply {:.3f}, rend={}, reuse={}) | SAO {:.3f} (otherCS {:.3f}, blur {:.3f}, fused={}, disp={}) | HBAO {:.3f} | Composite {:.3f}",
                 godraysTotal, ms(S::GodraysAccum), ms(S::GodraysApply), grStats.rendered, grStats.reused,
                 ms(S::SAO), ms(S::SAOOtherCS), ms(S::SAOBlur), saoblur::Enabled() ? 1 : 0, saoBlurDispatches, ms(S::HBAO), ms(S::Composite));
}
}  // namespace

bool Install() {
    if (!GetSettings().census) return false;
    const auto version = REL::Module::get().version();
    const auto* sites = SitesFor(version);
    const auto base = REL::Module::get().base();
    if (!sites) {
        logger::warn("Census: Fallout 4 {} has no configured hook sites yet; nothing hooked", version.string("."sv));
        return false;
    }
    if (sites->lightPass.site)
        originalLightPass = reinterpret_cast<Fn>(patch::HookCall("Census: light pass", base + sites->lightPass.site,
                                                                 base + sites->lightPass.target, reinterpret_cast<const void*>(&LightPassThunk)));
    if (sites->sunShadowMap.site)
        if (const auto original = patch::HookCall("Census: sun shadow map", base + sites->sunShadowMap.site, base + sites->sunShadowMap.target,
                                                  reinterpret_cast<const void*>(&SunShadowThunk)))
            originalShadowMap = reinterpret_cast<Fn>(original);
    for (const auto& call : sites->lampShadowMap)
        if (call.site)
            if (const auto original = patch::HookCall("Census: lamp shadow map", base + call.site, base + call.target, reinterpret_cast<const void*>(&LampShadowThunk)))
                originalShadowMap = reinterpret_cast<Fn>(original);
    if (sites->saoPass.site)
        originalSAO = reinterpret_cast<Fn>(patch::HookCall("Census: SAO", base + sites->saoPass.site,
                                                           base + sites->saoPass.target, reinterpret_cast<const void*>(&SAOThunk)));
    if (sites->hbaoPass.site)
        originalHBAO = reinterpret_cast<Fn>(patch::HookCall("Census: HBAO", base + sites->hbaoPass.site,
                                                            base + sites->hbaoPass.target, reinterpret_cast<const void*>(&HBAOThunk)));
    if (sites->compositePass.site)
        originalComposite = reinterpret_cast<Fn>(patch::HookCall("Census: composite", base + sites->compositePass.site,
                                                                 base + sites->compositePass.target, reinterpret_cast<const void*>(&CompositeThunk)));
    if (sites->frustumCull.site && sites->frustumCullOffset) {
        cullOffset = sites->frustumCullOffset;
        originalFrustumCull = reinterpret_cast<Fn>(patch::HookCall("Census: light cull", base + sites->frustumCull.site,
                                                                   base + sites->frustumCull.target, reinterpret_cast<const void*>(&FrustumCullThunk)));
    }
    gpu::Enable(GetSettings().censusGpuTimer);
    installed = true;
    logger::info("Census installed on {} (light pass {}, light cull {}, GPU timer {})", version.string("."sv),
                 originalLightPass != nullptr, originalFrustumCull != nullptr, GetSettings().censusGpuTimer);
    return true;
}

void OnPresent() {
    if (!installed) return;
    gpu::FrameEnd();
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReport >= std::chrono::seconds(GetSettings().reportSeconds)) {
        lastReport = now;
        Report();
    }
}
}  // namespace fl::census
