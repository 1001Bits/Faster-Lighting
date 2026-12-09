// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "VolumeBlur.h"

#include "Menu.h"
#include "Settings.h"

#include "g_VolumeBlurHVCS.h"

#include <Windows.h>

#include <cmath>

namespace fl::blur {
namespace {
namespace W = REX::W32;

template <class T>
void Release(T*& p) noexcept {
    if (p) p->Release();
    p = nullptr;
}

struct Params {
    float invSizeX, invSizeY, unused0, unused1;
    float maxU, maxV;
    std::uint32_t outW, outH;
};
static_assert(sizeof(Params) == 32);

bool installed = false;
bool broken = false;

W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* fusedShader = nullptr;
W::ID3D11Buffer* paramsBuffer = nullptr;
W::ID3D11SamplerState* pointClamp = nullptr;

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    return renderer ? renderer->GetRuntimeData().context : nullptr;
}

bool Prepare(W::ID3D11DeviceContext* context) {
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    if (fusedShader) return true;
    if (device->CreateComputeShader(g_VolumeBlurHVCS, sizeof(g_VolumeBlurHVCS), nullptr, &fusedShader) < 0) return false;
    W::D3D11_BUFFER_DESC cbDesc{sizeof(Params), W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
    if (device->CreateBuffer(&cbDesc, nullptr, &paramsBuffer) < 0) return false;
    // Matches FUN_1412ea3c0 / FUN_1412ea5e0: both s0 (input) and s1 (depth) are POINT CLAMP (filter=0, address=0).
    W::D3D11_SAMPLER_DESC sd{};
    sd.filter = W::D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.addressU = sd.addressV = sd.addressW = W::D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.maxAnisotropy = 1;
    sd.comparisonFunc = W::D3D11_COMPARISON_NEVER;
    sd.maxLOD = 3.402823466e+38f;
    if (device->CreateSamplerState(&sd, &pointClamp) < 0) return false;
    return true;
}

// Saves and restores all D3D11 state touched (CS + OM RTV/DSV + PS SRVs) so neither the device nor the game's state cache
// sees a resource hazard (Apply leaves inRt bound as OM RTV and outRt bound as a PS SRV).
struct SavedState {
    W::ID3D11ComputeShader* shader{};
    std::array<W::ID3D11ShaderResourceView*, 2> csSrvs{};
    W::ID3D11UnorderedAccessView* uav{};
    W::ID3D11Buffer* cb{};
    std::array<W::ID3D11SamplerState*, 2> samplers{};
    std::array<W::ID3D11RenderTargetView*, 8> rtvs{};
    W::ID3D11DepthStencilView* dsv{};
    std::array<W::ID3D11ShaderResourceView*, 8> psSrvs{};
    explicit SavedState(W::ID3D11DeviceContext* c) : context(c) {
        context->CSGetShader(&shader, nullptr, nullptr);
        context->CSGetShaderResources(0, 2, csSrvs.data());
        context->CSGetUnorderedAccessViews(0, 1, &uav);
        context->CSGetConstantBuffers(0, 1, &cb);
        context->CSGetSamplers(0, 2, samplers.data());
        context->OMGetRenderTargets(8, rtvs.data(), &dsv);
        context->PSGetShaderResources(0, 8, psSrvs.data());
        const std::array<W::ID3D11RenderTargetView*, 8> noRtv{};
        const std::array<W::ID3D11ShaderResourceView*, 8> noPsSrv{};
        context->OMSetRenderTargets(8, noRtv.data(), nullptr);
        context->PSSetShaderResources(0, 8, noPsSrv.data());
    }
    ~SavedState() {
        W::ID3D11UnorderedAccessView* noUav = nullptr;
        const std::array<W::ID3D11ShaderResourceView*, 2> noSrv{};
        context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        context->CSSetShaderResources(0, 2, noSrv.data());
        context->OMSetRenderTargets(8, rtvs.data(), dsv);
        context->PSSetShaderResources(0, 8, psSrvs.data());
        context->CSSetShaderResources(0, 2, csSrvs.data());
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetSamplers(0, 2, samplers.data());
        context->CSSetShader(shader, nullptr, 0);
        Release(shader);
        for (auto*& s : csSrvs) Release(s);
        Release(uav);
        Release(cb);
        for (auto*& s : samplers) Release(s);
        for (auto*& r : rtvs) Release(r);
        Release(dsv);
        for (auto*& s : psSrvs) Release(s);
    }
    W::ID3D11DeviceContext* context;
};
}  // namespace

bool SupportedVersion() noexcept {
    const auto v = REL::Module::get().version();
    if (REL::Module::IsVR()) return v == REL::Version(1, 4, 15, 0);
    return v == REL::Version(1, 5, 97, 0) || v == REL::Version(1, 6, 640, 0) || v == REL::Version(1, 6, 1170, 0) ||
           v == REL::Version(1, 6, 1179, 0) || v == REL::Version(1, 7, 104, 0);
}

bool Install() {
    if (installed) return true;
    if (!SupportedVersion()) return false;
    const auto& s = GetSettings();
    const bool wantToggle = menu::Available() || (s.developmentControls && (s.labTogglePart == "fastblur" || s.labTogglePart == "all"));
    if (!s.volumetricFastBlur && !wantToggle) return false;
    installed = true;
    logger::info("Volumetric fast blur installed (fused 2D groupshared pass)");
    return true;
}

bool Installed() noexcept { return installed; }

bool TryRun(std::int32_t inRtIdx, std::int32_t outRtIdx) {
    if (!installed || broken || !GetSettings().volumetricFastBlur) return false;
    const std::int32_t rtLimit = REL::Module::IsVR() ? RE::RENDER_TARGETS::kVRTOTAL : RE::RENDER_TARGETS::kTOTAL;
    if (inRtIdx < 0 || inRtIdx >= rtLimit || outRtIdx < 0 || outRtIdx >= rtLimit || inRtIdx == outRtIdx) return false;
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    auto* state = RE::BSGraphics::State::GetSingleton();
    auto* context = Context();
    if (!renderer || !state || !context) return false;
    if (!Prepare(context)) {
        broken = true;
        return false;
    }

    const auto& rts = renderer->GetRuntimeData().renderTargets;
    const auto& inRt = rts[inRtIdx];
    const auto& outRt = rts[outRtIdx];
    const auto& ds = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    if (!inRt.texture || !inRt.SRV || !outRt.texture || !outRt.UAV || !ds.depthSRV) return false;

    // Cache texture dimensions per ID3D11Texture2D* pointer (alternates between two RTs, 43 and 44).
    static std::array<W::ID3D11Texture2D*, 2> cachedTex{};
    static std::array<std::uint32_t, 2> cachedW{}, cachedH{};
    const auto texSize = [](W::ID3D11Texture2D* tex, std::uint32_t& w, std::uint32_t& h) {
        for (std::size_t i = 0; i < cachedTex.size(); ++i) {
            if (cachedTex[i] == tex) {
                w = cachedW[i];
                h = cachedH[i];
                return;
            }
        }
        W::D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        w = d.width;
        h = d.height;
        static std::size_t nextSlot = 0;
        const std::size_t slot = nextSlot;
        nextSlot ^= 1;
        cachedTex[slot] = tex;
        cachedW[slot] = w;
        cachedH[slot] = h;
    };
    std::uint32_t inWidth = 0, inHeight = 0, outWidth = 0, outHeight = 0;
    texSize(inRt.texture, inWidth, inHeight);
    texSize(outRt.texture, outWidth, outHeight);
    if (!inWidth || !inHeight || !outWidth || !outHeight) return false;

    // Exact CB0 and dispatch dimensions from BlurH/BlurCB (SE, AE, VR): when dynamicResolutionLock != 0,
    // dynamic resolution scaling is bypassed (dyn = 1.0).
    const bool fullRes = state->GetRuntimeData().dynamicResolutionLock != 0;
    float dynX = fullRes ? 1.0f : state->GetRuntimeData().dynamicResolutionWidthRatio;
    float dynY = fullRes ? 1.0f : state->GetRuntimeData().dynamicResolutionHeightRatio;
    if (!(dynX > 0.05f && dynX <= 1.0f)) dynX = 1.0f;
    if (!(dynY > 0.05f && dynY <= 1.0f)) dynY = 1.0f;

    const float inW = static_cast<float>(inWidth);
    const float inH = static_cast<float>(inHeight);
    const float invX = 1.0f / static_cast<float>(outWidth);
    const float invY = 1.0f / static_cast<float>(outHeight);
    const float maxU = static_cast<float>(std::max(0, static_cast<int>(inW * dynX) - 1)) / inW;
    const float maxV = static_cast<float>(std::max(0, static_cast<int>(inH * dynY) - 1)) / inH;
    const std::uint32_t outW = std::min(outWidth, std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::ceil(inW * dynX))));
    const std::uint32_t outH = std::min(outHeight, std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::ceil(inH * dynY))));

    const Params params{invX, invY, 0.0f, 0.0f, maxU, maxV, outW, outH};
    W::D3D11_MAPPED_SUBRESOURCE mapped{};
    if (context->Map(paramsBuffer, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &mapped) < 0) return false;
    std::memcpy(mapped.data, &params, sizeof(params));
    context->Unmap(paramsBuffer, 0);

    {
        SavedState saved(context);
        W::ID3D11UnorderedAccessView* targetUav = outRt.UAV;
        const std::array<W::ID3D11ShaderResourceView*, 2> srvs{inRt.SRV, ds.depthSRV};
        const std::array<W::ID3D11SamplerState*, 2> samplers{pointClamp, pointClamp};
        context->CSSetUnorderedAccessViews(0, 1, &targetUav, nullptr);
        context->CSSetShaderResources(0, 2, srvs.data());
        context->CSSetSamplers(0, 2, samplers.data());
        context->CSSetConstantBuffers(0, 1, &paramsBuffer);
        context->CSSetShader(fusedShader, nullptr, 0);
        context->Dispatch((outW + 31) / 32, (outH + 15) / 16, 1);
    }
    static bool loggedFirst = false;
    if (!loggedFirst && GetSettings().diagnostics) {
        loggedFirst = true;
        logger::info("Volumetric fast blur: first dispatch {}x{} (in {}x{}, rt {} -> {})", outW, outH, inWidth, inHeight, inRtIdx, outRtIdx);
    }
    return true;
}
}  // namespace fl::blur
