// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "VolumeReproject.h"

#include "g_VolumeReprojectCS.h"

#include <Windows.h>

#include <cmath>

namespace fl::reproject {
namespace {
namespace W = REX::W32;

template <class T>
void Release(T*& p) noexcept {
    if (p) p->Release();
    p = nullptr;
}

struct Params {
    float currInvVP[16];
    float prevVP[16];
    float deltaPos[4];
    std::uint32_t dims[4];
};
static_assert(sizeof(Params) == 160);

W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* shader = nullptr;
W::ID3D11Buffer* paramsBuf = nullptr;
W::ID3D11SamplerState* linearClamp = nullptr;
W::ID3D11Texture3D* prevTex = nullptr;
W::ID3D11ShaderResourceView* prevSrv = nullptr;
W::D3D11_TEXTURE3D_DESC prevDesc{};
bool broken = false;
bool hasHistory = false;

std::array<float, 16> prevVP{};
std::array<float, 3> prevPos{};
std::array<float, 3> prevSun{};

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    return renderer ? renderer->GetRuntimeData().context : nullptr;
}

const float* ConstantsBase() noexcept { return reinterpret_cast<const float*>(REL::Offset(0x3232F10).address()); }
const float* PosAdjust() noexcept { return reinterpret_cast<const float*>(REL::Offset(0x302820C).address()); }

bool FetchAcc(W::ID3D11Resource*& res, W::ID3D11UnorderedAccessView*& uav, W::ID3D11ShaderResourceView*& srv, W::D3D11_TEXTURE3D_DESC& desc) noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (!renderer) return false;
    const auto& a = renderer->GetRendererData().texture3DRenderTargets[RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION];
    uav = reinterpret_cast<W::ID3D11UnorderedAccessView*>(a.unk08);
    srv = reinterpret_cast<W::ID3D11ShaderResourceView*>(a.unk10);
    if (!uav || !srv) return false;
    srv->GetResource(&res);
    if (!res) return false;
    W::ID3D11Texture3D* tex = nullptr;
    if (res->QueryInterface(W::IID_ID3D11Texture3D, reinterpret_cast<void**>(&tex)) < 0 || !tex) {
        res->Release();
        res = nullptr;
        return false;
    }
    tex->GetDesc(&desc);
    tex->Release();
    return true;
}

bool Prepare(W::ID3D11DeviceContext* context, const W::D3D11_TEXTURE3D_DESC& accDesc, W::ID3D11ShaderResourceView* accSrv) {
    if (broken) return false;
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    if (!shader) {
        if (device->CreateComputeShader(g_VolumeReprojectCS, sizeof(g_VolumeReprojectCS), nullptr, &shader) < 0) {
            broken = true;
            return false;
        }
        W::D3D11_BUFFER_DESC cbDesc{sizeof(Params), W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (device->CreateBuffer(&cbDesc, nullptr, &paramsBuf) < 0) {
            broken = true;
            return false;
        }
        W::D3D11_SAMPLER_DESC sd{};
        sd.filter = W::D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.addressU = sd.addressV = sd.addressW = W::D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.maxAnisotropy = 1;
        sd.comparisonFunc = W::D3D11_COMPARISON_NEVER;
        sd.maxLOD = 3.402823466e+38f;
        if (device->CreateSamplerState(&sd, &linearClamp) < 0) {
            broken = true;
            return false;
        }
    }
    if (prevTex && prevDesc.width == accDesc.width && prevDesc.height == accDesc.height && prevDesc.depth == accDesc.depth &&
        prevDesc.format == accDesc.format)
        return true;
    Release(prevSrv);
    Release(prevTex);
    hasHistory = false;
    auto d = accDesc;
    d.usage = W::D3D11_USAGE_DEFAULT;
    d.bindFlags = W::D3D11_BIND_SHADER_RESOURCE;
    d.cpuAccessFlags = 0;
    d.miscFlags = 0;
    W::D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    accSrv->GetDesc(&srvDesc);
    if (device->CreateTexture3D(&d, nullptr, &prevTex) < 0 || device->CreateShaderResourceView(prevTex, &srvDesc, &prevSrv) < 0) {
        Release(prevSrv);
        Release(prevTex);
        broken = true;
        return false;
    }
    prevDesc = d;
    return true;
}

struct SavedState {
    W::ID3D11ComputeShader* shader{};
    std::array<W::ID3D11ShaderResourceView*, 3> srvs{};
    W::ID3D11UnorderedAccessView* uav{};
    W::ID3D11Buffer* cb{};
    W::ID3D11SamplerState* sampler{};
    explicit SavedState(W::ID3D11DeviceContext* c) : context(c) {
        context->CSGetShader(&shader, nullptr, nullptr);
        context->CSGetShaderResources(0, 3, srvs.data());
        context->CSGetUnorderedAccessViews(0, 1, &uav);
        context->CSGetConstantBuffers(0, 1, &cb);
        context->CSGetSamplers(0, 1, &sampler);
    }
    ~SavedState() {
        W::ID3D11UnorderedAccessView* noUav = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        context->CSSetShaderResources(0, 3, srvs.data());
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetSamplers(0, 1, &sampler);
        context->CSSetShader(shader, nullptr, 0);
        Release(shader);
        for (auto*& s : srvs) Release(s);
        Release(uav);
        Release(cb);
        Release(sampler);
    }
    W::ID3D11DeviceContext* context;
};
}  // namespace

void OnGenerated(void* descriptor) {
    if (!descriptor || broken || REL::Module::IsVR() || REL::Module::get().version() != REL::Version(1, 5, 97, 0)) return;
    auto* context = Context();
    if (!context) return;
    W::ID3D11Resource* accRes = nullptr;
    W::ID3D11UnorderedAccessView* accUav = nullptr;
    W::ID3D11ShaderResourceView* accSrv = nullptr;
    W::D3D11_TEXTURE3D_DESC accDesc{};
    if (!FetchAcc(accRes, accUav, accSrv, accDesc)) return;
    if (Prepare(context, accDesc, accSrv)) {
        context->CopyResource(prevTex, accRes);
        const float* cb = ConstantsBase();
        std::memcpy(prevVP.data(), cb, sizeof(prevVP));
        std::memcpy(prevPos.data(), PosAdjust(), sizeof(prevPos));
        std::memcpy(prevSun.data(), cb + 19 * 4, sizeof(prevSun));
        hasHistory = true;
    }
    accRes->Release();
}

bool TryReproject(void* descriptor) {
    if (!descriptor || broken || REL::Module::IsVR() || REL::Module::get().version() != REL::Version(1, 5, 97, 0)) return true;
    if (!hasHistory) return false;
    auto* context = Context();
    if (!context) return true;

    const float* cb = ConstantsBase();
    const float* pos = PosAdjust();
    const float dx = pos[0] - prevPos[0];
    const float dy = pos[1] - prevPos[1];
    const float dz = pos[2] - prevPos[2];
    const float dist2 = dx * dx + dy * dy + dz * dz;
    if (dist2 > 256.0f * 256.0f) {
        hasHistory = false;
        return false;  // teleport / fast travel: force a fresh build
    }
    // Zero-cost skip when camera and sun are stationary.
    if (dist2 < 1e-6f && std::memcmp(cb, prevVP.data(), sizeof(prevVP)) == 0 && std::memcmp(cb + 19 * 4, prevSun.data(), sizeof(prevSun)) == 0)
        return true;

    const auto* d = static_cast<const std::uint8_t*>(descriptor);
    const std::uint32_t w = *reinterpret_cast<const std::uint32_t*>(d + 0x30);
    const std::uint32_t h = *reinterpret_cast<const std::uint32_t*>(d + 0x34);
    const std::uint32_t z = *reinterpret_cast<const std::uint32_t*>(d + 0x38);
    const std::uint32_t covX = (w >> 5) << 5;
    const std::uint32_t covY = (h >> 5) << 5;
    auto* rep = *reinterpret_cast<std::uint8_t* const*>(d + 0x78);
    auto* invRep = *reinterpret_cast<std::uint8_t* const*>(d + 0x80);
    auto* repSrv = rep ? *reinterpret_cast<W::ID3D11ShaderResourceView* const*>(rep + 0x10) : nullptr;
    auto* invRepSrv = invRep ? *reinterpret_cast<W::ID3D11ShaderResourceView* const*>(invRep + 0x10) : nullptr;
    if (!covX || !covY || !z || !repSrv || !invRepSrv) return true;

    W::ID3D11Resource* accRes = nullptr;
    W::ID3D11UnorderedAccessView* accUav = nullptr;
    W::ID3D11ShaderResourceView* accSrv = nullptr;
    W::D3D11_TEXTURE3D_DESC accDesc{};
    if (!FetchAcc(accRes, accUav, accSrv, accDesc)) return true;
    accRes->Release();
    if (!prevTex || prevDesc.width != accDesc.width || prevDesc.height != accDesc.height || prevDesc.depth != accDesc.depth) {
        hasHistory = false;
        return false;
    }

    Params params{};
    std::memcpy(params.currInvVP, cb + 4 * 4, sizeof(params.currInvVP));
    std::memcpy(params.prevVP, prevVP.data(), sizeof(params.prevVP));
    params.deltaPos[0] = dx;
    params.deltaPos[1] = dy;
    params.deltaPos[2] = dz;
    params.deltaPos[3] = 0.0f;
    params.dims[0] = covX;
    params.dims[1] = covY;
    params.dims[2] = z;
    params.dims[3] = 0;

    W::D3D11_MAPPED_SUBRESOURCE m{};
    if (context->Map(paramsBuf, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &m) < 0) return true;
    std::memcpy(m.data, &params, sizeof(params));
    context->Unmap(paramsBuf, 0);

    SavedState saved(context);
    const std::array<W::ID3D11ShaderResourceView*, 3> srvs{prevSrv, invRepSrv, repSrv};
    context->CSSetUnorderedAccessViews(0, 1, &accUav, nullptr);
    context->CSSetShaderResources(0, 3, srvs.data());
    context->CSSetSamplers(0, 1, &linearClamp);
    context->CSSetConstantBuffers(0, 1, &paramsBuf);
    context->CSSetShader(shader, nullptr, 0);
    context->Dispatch((covX + 7) / 8, (covY + 7) / 8, (z + 3) / 4);
    return true;
}
}  // namespace fl::reproject
