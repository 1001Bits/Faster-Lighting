// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "TiledLighting.h"

#include "GpuTimer.h"
#include "Renderer.h"
#include "Settings.h"

#include <d3d11.h>

#include "TiledLightingFusedAmbCS.h"
#include "TiledLightingFusedNoAmbCS.h"
#include "TiledLightingFusedVRAmbCS.h"
#include "TiledLightingFusedVRNoAmbCS.h"

namespace fl::tiled {
namespace {
using ComputeRunFn = void (*)(void* self, std::uint32_t tech, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz);

struct FakeComputeShader {
    std::uint32_t id{};
    std::uint32_t pad{};
    ID3D11ComputeShader* shader{};
};
using RendererRunCSFn = void (*)(void* renderer, const FakeComputeShader* cs, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz);

struct Sites {
    REL::Version version;
    std::uintptr_t vtableRunSlot;    // VTABLE_BSComputeShader + 0x10 (BSComputeShader::Run)
    std::uintptr_t gRenderer;        // BSGraphics::gRenderer
    std::uintptr_t runComputeShader; // BSGraphics::Renderer::RunComputeShader
    std::uintptr_t minLightsValue;   // SettingT<INIPrefSettingCollection> iTiledLightingMinLights:Display (+0x08 value, +0x10 name ptr)
};

// Verified from Combined Ghidra (read-only). NG/AE/VR filled in as mapped.
constexpr std::array<Sites, 6> kSites{{
    {REL::Version{1, 10, 163, 0}, 0x309ED88, 0x61E0900, 0x1D100E0, 0x38C9428},
    {REL::Version{1, 10, 984, 0}, 0x2704938, 0x3769600, 0x1701EA0, 0x2D26040},
    {REL::Version{1, 11, 191, 0}, 0x29120C8, 0x3A0F400, 0x181CB90, 0x2F8CB50},
    {REL::Version{1, 11, 221, 0}, 0x29120D8, 0x3A0F480, 0x181CCB0, 0x2F8CB90},
    {REL::Version{1, 11, 240, 0}, 0x291B888, 0x3A25D00, 0x181D170, 0x2F97BE0},
    {REL::Version{1, 2, 72, 0}, 0x30C0C18, 0x6239340, 0x1D92910, 0x391DC30},
}};

constexpr std::int32_t kFusedMinLights = 20;

const Sites* SitesFor(REL::Version v) noexcept {
    for (const auto& s : kSites)
        if (s.version == v) return &s;
    return nullptr;
}

ComputeRunFn originalComputeRun = nullptr;
RendererRunCSFn rendererRunCS = nullptr;
void* rendererPtr = nullptr;

ID3D11ComputeShader* fusedNoAmbCS = nullptr;
ID3D11ComputeShader* fusedAmbCS = nullptr;
bool shaderInitAttempted = false;
bool shadersReady = false;
bool installed = false;
std::atomic<bool> enabled{true};
std::atomic<std::uint64_t> dispatchCount{0};
std::int32_t* minLightsPtr = nullptr;
std::int32_t originalMinLights = 40;
bool minLightsCaptured = false;

void SyncMinLights(bool on) noexcept {
    if (!minLightsPtr || !minLightsCaptured) return;
    if (originalMinLights <= kFusedMinLights) return;
    const std::int32_t want = on ? kFusedMinLights : originalMinLights;
    if (*minLightsPtr != want) {
        *minLightsPtr = want;
    }
}

bool EnsureShaders() noexcept {
    if (shadersReady) return true;
    if (shaderInitAttempted) return false;
    shaderInitAttempted = true;
    auto* rd = renderer::Data();
    auto* dev = rd ? reinterpret_cast<ID3D11Device*>(rd->device) : nullptr;
    if (!dev) {
        shaderInitAttempted = false;  // device not ready yet, retry next frame
        return false;
    }
    const bool isVR = REL::Module::get().version() == REL::Version{1, 2, 72, 0};
    const void* bcNoAmb = isVR ? static_cast<const void*>(kTiledLightingFusedVRNoAmbCS) : static_cast<const void*>(kTiledLightingFusedNoAmbCS);
    const std::size_t szNoAmb = isVR ? sizeof(kTiledLightingFusedVRNoAmbCS) : sizeof(kTiledLightingFusedNoAmbCS);
    const void* bcAmb = isVR ? static_cast<const void*>(kTiledLightingFusedVRAmbCS) : static_cast<const void*>(kTiledLightingFusedAmbCS);
    const std::size_t szAmb = isVR ? sizeof(kTiledLightingFusedVRAmbCS) : sizeof(kTiledLightingFusedAmbCS);
    const HRESULT hr0 = dev->CreateComputeShader(bcNoAmb, szNoAmb, nullptr, &fusedNoAmbCS);
    const HRESULT hr1 = dev->CreateComputeShader(bcAmb, szAmb, nullptr, &fusedAmbCS);
    if (FAILED(hr0) || FAILED(hr1) || !fusedNoAmbCS || !fusedAmbCS) {
        logger::error("TiledLighting: CreateComputeShader failed (hr0=0x{:08X}, hr1=0x{:08X}); falling back to vanilla",
                      static_cast<std::uint32_t>(hr0), static_cast<std::uint32_t>(hr1));
        if (fusedNoAmbCS) { fusedNoAmbCS->Release(); fusedNoAmbCS = nullptr; }
        if (fusedAmbCS) { fusedAmbCS->Release(); fusedAmbCS = nullptr; }
        return false;
    }
    shadersReady = true;
    logger::info("TiledLighting: fused single-pass 2.5D {} tiled compute shaders compiled and ready", isVR ? "VR stereo" : "flat");
    return true;
}

void ComputeRunThunk(void* self, std::uint32_t tech, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz) {
    fl::PollMcmChanges();
    const char* name = self ? *reinterpret_cast<const char* const*>(static_cast<const std::uint8_t*>(self) + 0x18) : nullptr;
    if (name && std::strcmp(name, "DFTiledLighting") == 0) {
        if (enabled.load(std::memory_order_relaxed) && rendererRunCS && rendererPtr && EnsureShaders()) {
            // Skip Pass 1 (tech 0: 4x4 depth min/max) and Pass 2 (tech 3..18: NxN tile light cull)
            if (tech == 0 || tech >= 3) return;
            // Replace Pass 3 (tech 1: no ambient, tech 2: ambient) with our fused single-pass 8x8 CS
            FakeComputeShader fake{tech, 0, tech == 2 ? fusedAmbCS : fusedNoAmbCS};
            dispatchCount.fetch_add(1, std::memory_order_relaxed);
            gpu::Begin(gpu::Span::TiledShade);
            rendererRunCS(rendererPtr, &fake, gx, gy, gz);
            gpu::End(gpu::Span::TiledShade);
            return;
        }
        // Vanilla path (also timed when census is active)
        dispatchCount.fetch_add(1, std::memory_order_relaxed);
        const auto span = tech == 0 ? gpu::Span::TiledDepth : (tech <= 2 ? gpu::Span::TiledShade : gpu::Span::TiledCull);
        gpu::Begin(span);
        originalComputeRun(self, tech, gx, gy, gz);
        gpu::End(span);
        return;
    }
    originalComputeRun(self, tech, gx, gy, gz);
}
}  // namespace

bool Install() {
    const auto version = REL::Module::get().version();
    const auto* sites = SitesFor(version);
    if (!sites || !sites->vtableRunSlot) {
        logger::warn("TiledLighting: Fallout 4 {} has no configured hook sites yet", version.string("."sv));
        return false;
    }
    const auto base = REL::Module::get().base();
    const auto slot = base + sites->vtableRunSlot;
    originalComputeRun = *reinterpret_cast<ComputeRunFn*>(slot);
    if (!originalComputeRun) return false;
    rendererPtr = reinterpret_cast<void*>(base + sites->gRenderer);
    rendererRunCS = reinterpret_cast<RendererRunCSFn>(base + sites->runComputeShader);
    if (sites->minLightsValue) {
        const auto* namePtr = *reinterpret_cast<const char* const*>(base + sites->minLightsValue + 8);
        if (namePtr && std::strcmp(namePtr, "iTiledLightingMinLights:Display") == 0) {
            minLightsPtr = reinterpret_cast<std::int32_t*>(base + sites->minLightsValue);
        } else {
            logger::warn("TiledLighting: iTiledLightingMinLights validation mismatch; leaving threshold untouched");
        }
    }
    enabled.store(GetSettings().fusedTiledLighting, std::memory_order_relaxed);
    REL::safe_write(slot, reinterpret_cast<std::uintptr_t>(&ComputeRunThunk));
    installed = true;
    logger::info("TiledLighting: hooked BSComputeShader::Run at {} (FusedTiledLighting={})",
                 reinterpret_cast<const void*>(slot), enabled.load(std::memory_order_relaxed));
    return true;
}

void OnGameDataReady() noexcept {
    if (!installed || !minLightsPtr || minLightsCaptured) return;
    originalMinLights = *minLightsPtr;
    minLightsCaptured = true;
    const bool on = enabled.load(std::memory_order_relaxed);
    SyncMinLights(on);
    logger::info("TiledLighting: iTiledLightingMinLights captured={} active={}", originalMinLights, *minLightsPtr);
}

bool Installed() noexcept { return installed; }
void SetEnabled(bool on) noexcept {
    enabled.store(on, std::memory_order_relaxed);
    SyncMinLights(on);
}
bool Enabled() noexcept { return enabled.load(std::memory_order_relaxed); }
std::uint64_t TakeDispatches() noexcept { return dispatchCount.exchange(0, std::memory_order_relaxed); }
}  // namespace fl::tiled
