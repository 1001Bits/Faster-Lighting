// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "SAOBlur.h"

#include "GpuTimer.h"
#include "Patch.h"
#include "Renderer.h"
#include "Settings.h"

#include <d3d11.h>

#include "SAOBlurFusedCS.h"

namespace fl::saoblur {
namespace {
using EffectDispatchFn = void (*)(void* effectThis, void* param, void* arg3, std::uint32_t arg4, void* arg5);

struct FakeComputeShader {
    std::uint32_t id{};
    std::uint32_t pad{};
    ID3D11ComputeShader* shader{};
};
using RendererRunCSFn = void (*)(void* renderer, const FakeComputeShader* cs, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz);

struct Sites {
    REL::Version version;
    std::uintptr_t hBlurVtableDispatch;  // BSImagespaceShaderSAOBlurHCS_2 + 0x10 (BSImagespaceShader::Dispatch)
    std::uintptr_t vBlurVtableDispatch;  // BSImagespaceShaderSAOBlurVCS_2 + 0x10 (BSImagespaceShader::Dispatch)
    std::uintptr_t dispatchRunCallSite;  // CALL BSGraphics::Renderer::RunComputeShader inside BSImagespaceShader::Dispatch
    std::uintptr_t runComputeShader;     // BSGraphics::Renderer::RunComputeShader
};

// Verified from Combined Ghidra (read-only). NG/AE/VR filled in as mapped.
constexpr std::array<Sites, 6> kSites{{
    {REL::Version{1, 10, 163, 0}, 0x3093888, 0x30939F8, 0x28C8F24, 0x1D100E0},
    {REL::Version{1, 10, 984, 0}, 0x26F9DF0, 0x26F9F50, 0x20F1B04, 0x1701EA0},
    {REL::Version{1, 11, 191, 0}, 0x2907580, 0x29076E0, 0x2247104, 0x181CB90},
    {REL::Version{1, 11, 221, 0}, 0x2907590, 0x29076F0, 0x22471E4, 0x181CCB0},
    {REL::Version{1, 11, 240, 0}, 0x2910D40, 0x2910EA0, 0x224EC14, 0x181D170},
    {REL::Version{1, 2, 72, 0}, 0x30B36F8, 0x30B3868, 0x2909232, 0x1D92910},
}};

const Sites* SitesFor(REL::Version v) noexcept {
    for (const auto& s : kSites)
        if (s.version == v) return &s;
    return nullptr;
}

EffectDispatchFn origHDispatch = nullptr;
EffectDispatchFn origVDispatch = nullptr;
RendererRunCSFn origRunCS = nullptr;

ID3D11ComputeShader* fusedBlurCS = nullptr;
bool shaderInitAttempted = false;
bool shaderReady = false;
bool installed = false;
std::atomic<bool> enabled{true};
std::atomic<std::uint64_t> dispatchCount{0};

// Render-thread state linking HBlur -> VBlur within the same SAO pass
void* capturedRawAOTex = nullptr;
std::uint32_t capturedHeight = 0;
bool skipCapturedH = false;
thread_local ID3D11ComputeShader* tlsOverrideCS = nullptr;
thread_local bool tlsInBlur = false;

bool EnsureShader() noexcept {
    if (shaderReady) return true;
    if (shaderInitAttempted) return false;
    shaderInitAttempted = true;
    auto* rd = renderer::Data();
    auto* dev = rd ? reinterpret_cast<ID3D11Device*>(rd->device) : nullptr;
    if (!dev) {
        shaderInitAttempted = false;
        return false;
    }
    const HRESULT hr = dev->CreateComputeShader(kSAOBlurFusedCS, sizeof(kSAOBlurFusedCS), nullptr, &fusedBlurCS);
    if (FAILED(hr) || !fusedBlurCS) {
        logger::error("SAOBlur: CreateComputeShader failed (hr=0x{:08X}); falling back to vanilla", static_cast<std::uint32_t>(hr));
        fusedBlurCS = nullptr;
        return false;
    }
    shaderReady = true;
    logger::info("SAOBlur: fused 2D groupshared bilateral blur compute shader compiled and ready");
    return true;
}

void RunCSThunk(void* renderer, const FakeComputeShader* cs, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz) {
    if (tlsOverrideCS) {
        FakeComputeShader fake{0, 0, tlsOverrideCS};
        origRunCS(renderer, &fake, gx, gy, gz);
        return;
    }
    if (fl::saoblur::InSAOPass() && !tlsInBlur) {
        gpu::Begin(gpu::Span::SAOOtherCS);
        origRunCS(renderer, cs, gx, gy, gz);
        gpu::End(gpu::Span::SAOOtherCS);
        return;
    }
    origRunCS(renderer, cs, gx, gy, gz);
}

void HBlurDispatchThunk(void* effectThis, void* param, void* arg3, std::uint32_t arg4, void* arg5) {
    fl::PollMcmChanges();
    skipCapturedH = false;
    capturedRawAOTex = nullptr;
    capturedHeight = 0;

    if (enabled.load(std::memory_order_relaxed) && origRunCS && effectThis && param && EnsureShader()) {
        auto** texArray = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(effectThis) + 0x48);
        const auto h = *reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(param) + 0x84);
        if (texArray && texArray[1] && h > 0 && h <= 8192) {
            capturedRawAOTex = texArray[1];
            capturedHeight = h;
            skipCapturedH = true;
            return;
        }
    }

    tlsInBlur = true;
    gpu::Begin(gpu::Span::SAOBlur);
    origHDispatch(effectThis, param, arg3, arg4, arg5);
    gpu::End(gpu::Span::SAOBlur);
    tlsInBlur = false;
}

void VBlurDispatchThunk(void* effectThis, void* param, void* arg3, std::uint32_t arg4, void* arg5) {
    if (skipCapturedH && capturedRawAOTex && effectThis && param && fusedBlurCS) {
        skipCapturedH = false;
        auto** texArray = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(effectThis) + 0x48);
        auto* gxPtr = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(param) + 0x80);
        auto* gyPtr = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(param) + 0x84);
        const auto w = *gxPtr;
        const auto origGy = *gyPtr;
        if (texArray && w > 0 && w <= 8192 && capturedHeight > 0) {
            void* origSrcTex = texArray[1];
            texArray[1] = capturedRawAOTex;
            *gxPtr = (w + 15u) / 16u;
            *gyPtr = (capturedHeight + 15u) / 16u;
            tlsOverrideCS = fusedBlurCS;
            dispatchCount.fetch_add(1, std::memory_order_relaxed);
            gpu::Begin(gpu::Span::SAOBlur);
            origVDispatch(effectThis, param, arg3, arg4, arg5);
            gpu::End(gpu::Span::SAOBlur);
            tlsOverrideCS = nullptr;
            texArray[1] = origSrcTex;
            *gxPtr = w;
            *gyPtr = origGy;
            return;
        }
    }

    skipCapturedH = false;
    tlsInBlur = true;
    gpu::Begin(gpu::Span::SAOBlur);
    origVDispatch(effectThis, param, arg3, arg4, arg5);
    gpu::End(gpu::Span::SAOBlur);
    tlsInBlur = false;
}
}  // namespace

bool Install() {
    const auto version = REL::Module::get().version();
    const auto* sites = SitesFor(version);
    if (!sites || !sites->hBlurVtableDispatch || !sites->vBlurVtableDispatch || !sites->dispatchRunCallSite) {
        logger::warn("SAOBlur: Fallout 4 {} has no configured hook sites yet", version.string("."sv));
        return false;
    }
    const auto base = REL::Module::get().base();
    origRunCS = reinterpret_cast<RendererRunCSFn>(
        patch::HookCall("SAOBlur: RunComputeShader", base + sites->dispatchRunCallSite, base + sites->runComputeShader,
                        reinterpret_cast<const void*>(&RunCSThunk)));
    if (!origRunCS) return false;

    const auto hSlot = base + sites->hBlurVtableDispatch;
    const auto vSlot = base + sites->vBlurVtableDispatch;
    origHDispatch = *reinterpret_cast<EffectDispatchFn*>(hSlot);
    origVDispatch = *reinterpret_cast<EffectDispatchFn*>(vSlot);
    if (!origHDispatch || !origVDispatch) return false;

    enabled.store(GetSettings().fastSAOBlur, std::memory_order_relaxed);
    REL::safe_write(hSlot, reinterpret_cast<std::uintptr_t>(&HBlurDispatchThunk));
    REL::safe_write(vSlot, reinterpret_cast<std::uintptr_t>(&VBlurDispatchThunk));
    installed = true;
    logger::info("SAOBlur: hooked H/V blur dispatch vtables (FastBlur={})", enabled.load(std::memory_order_relaxed));
    return true;
}

bool Installed() noexcept { return installed; }
void SetEnabled(bool on) noexcept { enabled.store(on, std::memory_order_relaxed); }
bool Enabled() noexcept { return enabled.load(std::memory_order_relaxed); }
std::uint64_t TakeDispatches() noexcept { return dispatchCount.exchange(0, std::memory_order_relaxed); }
namespace { thread_local bool tlsInSAO = false; }
void SetInSAOPass(bool in) noexcept { tlsInSAO = in; }
bool InSAOPass() noexcept { return tlsInSAO; }
}  // namespace fl::saoblur
