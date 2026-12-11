// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Godrays.h"

#include "GodraysReprojectShaders.h"
#include "GpuTimer.h"
#include "Patch.h"
#include "Settings.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

namespace fl::godrays {
namespace {
using Microsoft::WRL::ComPtr;
using Fn = std::uintptr_t (*)(void*, void*, void*, void*);

using GfsdkBeginFn = std::int32_t (*)(
    void* ctx, ID3D11DeviceContext* d3dCtx, const void* viewerDesc,
    ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* depthSrv,
    const void* mediumDesc, float distScale, std::uint32_t technique,
    std::uint32_t bufferSize, bool useTess, std::uint32_t tessQuality);

using GfsdkApplyFn = std::int32_t (*)(
    void* ctx, ID3D11DeviceContext* d3dCtx,
    ID3D11RenderTargetView* sceneRtv, ID3D11ShaderResourceView* sceneDepthSrv,
    const void* postProcessDesc, std::uint32_t upsampleQuality,
    float blendFactor, ID3D11BlendState* blendState);

constexpr const char* kGfsdkDll = "GFSDK_GodraysLib.x64.dll";
constexpr const char* kGfsdkBeginSym =
    "?GFSDK_GodraysLib_BeginAccumulation@@YA?AW4GFSDK_GodraysLib_Status@@PEAUGFSDK_GodraysLib_Ctx@@"
    "PEAUID3D11DeviceContext@@PEBUGFSDK_GodraysLib_ViewerDesc@@PEAUID3D11RenderTargetView@@"
    "PEAUID3D11ShaderResourceView@@PEBUGFSDK_GodraysLib_MediumDesc@@MW4GFSDK_GodraysLib_Technique@@"
    "W4GFSDK_GodraysLib_BufferSize@@_NI@Z";
constexpr const char* kGfsdkApplySym =
    "?GFSDK_GodraysLib_ApplyLighting@@YA?AW4GFSDK_GodraysLib_Status@@PEAUGFSDK_GodraysLib_Ctx@@"
    "PEAUID3D11DeviceContext@@PEAUID3D11RenderTargetView@@PEAUID3D11ShaderResourceView@@"
    "PEBUGFSDK_GodraysLib_PostProcessDesc@@W4GFSDK_GodraysLib_UpsampleQuality@@MPEAUID3D11BlendState@@@Z";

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

struct alignas(16) ReprojCB {
    float reprojMat[16];
    float uvScale[2];
    float depthUvScale[2];
    float uvClampMin[2];
    float uvClampMax[2];
    float texelSize[2];
    float pad[2];
};

// Double-precision 4x4 Gauss-Jordan inverse * prev (row-vector convention: clip * inv(cur) * prev).
bool ComputeReprojMatrix(const float cur[16], const float prev[16], float out[16]) noexcept {
    double a[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = static_cast<double>(cur[r * 4 + c]);
            a[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        double best = std::fabs(a[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double v = std::fabs(a[r][col]);
            if (v > best) {
                best = v;
                pivot = r;
            }
        }
        if (best < 1e-18 || !std::isfinite(best)) return false;
        if (pivot != col) {
            for (int k = 0; k < 8; ++k) std::swap(a[col][k], a[pivot][k]);
        }
        const double invDiag = 1.0 / a[col][col];
        for (int k = 0; k < 8; ++k) a[col][k] *= invDiag;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double f = a[r][col];
            if (f == 0.0) continue;
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[col][k];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a[r][k + 4] * static_cast<double>(prev[k * 4 + c]);
            if (!std::isfinite(sum)) return false;
            out[r * 4 + c] = static_cast<float>(sum);
        }
    }
    return true;
}

Fn origBegin = nullptr, origSetupDepth = nullptr, origDepthGeom = nullptr, origRenderVol = nullptr, origEnd = nullptr, origApply = nullptr;
GfsdkBeginFn origGfsdkBegin = nullptr;
GfsdkApplyFn origGfsdkApply = nullptr;
bool installed = false;
bool canSkip = false;
bool canReproject = false;
std::atomic<std::uint32_t> updateEveryN{1};
std::atomic<std::uint64_t> renderedCount{0};
std::atomic<std::uint64_t> reusedCount{0};

// Render-thread state
bool haveValidVolume = false;
bool haveCache = false;
bool skipThisFrame = false;
bool renderedVolumeThisFrame = false;
std::uint32_t skipStep = 0;
std::chrono::steady_clock::time_point lastCallTime{};
bool haveCallTime = false;
float lastCamPos[3]{};
float lastCamBasis[9]{};  // 3 rows of NiCamera world rotation (+0x70, +0x80, +0x90)
bool haveCamPose = false;

std::uint32_t activeVpW = 0;
std::uint32_t activeVpH = 0;
std::uint32_t cacheVpW = 0;
std::uint32_t cacheVpH = 0;
float prevViewProj[16]{};

// Pointer-keyed descriptor caches to avoid per-frame GetResource/QueryInterface/GetDesc calls.
ID3D11RenderTargetView* lastRtvKey = nullptr;
UINT lastRtvW = 0, lastRtvH = 0, lastRtvSamples = 0;
DXGI_FORMAT lastRtvFmt = DXGI_FORMAT_UNKNOWN;
bool lastRtvValid = false;

ID3D11ShaderResourceView* lastDepthKey = nullptr;
UINT lastDepthW = 0, lastDepthH = 0;
bool lastDepthMsaa = false;
bool lastDepthValid = false;

// D3D11 resources for cached god-ray inscattering, cached depth, and reprojection (render thread only).
struct ReprojState {
    ID3D11Device* device = nullptr;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> compositePs;
    ComPtr<ID3D11PixelShader> compositeMsaaPs;
    ComPtr<ID3D11PixelShader> reprojectPs;
    ComPtr<ID3D11PixelShader> reprojectMsaaPs;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> linearSampler;
    ComPtr<ID3D11SamplerState> pointSampler;
    ComPtr<ID3D11BlendState> opaqueBlend;
    ComPtr<ID3D11BlendState> additiveMrtBlend;
    ComPtr<ID3D11DepthStencilState> noDepthDss;
    ComPtr<ID3D11RasterizerState> noCullRs;

    ComPtr<ID3D11Texture2D> cacheTex;
    ComPtr<ID3D11RenderTargetView> cacheRtv;
    ComPtr<ID3D11ShaderResourceView> cacheSrv;
    ComPtr<ID3D11Texture2D> prevDepthTex;
    ComPtr<ID3D11RenderTargetView> prevDepthRtv;
    ComPtr<ID3D11ShaderResourceView> prevDepthSrv;
    UINT cacheW = 0;
    UINT cacheH = 0;
    DXGI_FORMAT cacheFmt = DXGI_FORMAT_UNKNOWN;

    void ResetAll() noexcept {
        prevDepthSrv.Reset();
        prevDepthRtv.Reset();
        prevDepthTex.Reset();
        cacheSrv.Reset();
        cacheRtv.Reset();
        cacheTex.Reset();
        cacheW = cacheH = 0;
        cacheFmt = DXGI_FORMAT_UNKNOWN;
        noCullRs.Reset();
        noDepthDss.Reset();
        additiveMrtBlend.Reset();
        opaqueBlend.Reset();
        pointSampler.Reset();
        linearSampler.Reset();
        cb.Reset();
        reprojectMsaaPs.Reset();
        reprojectPs.Reset();
        compositeMsaaPs.Reset();
        compositePs.Reset();
        vs.Reset();
        device = nullptr;
        lastRtvKey = nullptr;
        lastDepthKey = nullptr;
    }

    bool EnsureDeviceResources(ID3D11Device* dev) noexcept {
        if (!dev) return false;
        if (device == dev && vs && compositePs && compositeMsaaPs && reprojectPs && reprojectMsaaPs && cb &&
            linearSampler && pointSampler && opaqueBlend && additiveMrtBlend && noDepthDss && noCullRs)
            return true;
        ResetAll();
        device = dev;

        if (FAILED(dev->CreateVertexShader(shaders::kGodraysFullscreenVS, sizeof(shaders::kGodraysFullscreenVS), nullptr, &vs)))
            return false;
        if (FAILED(dev->CreatePixelShader(shaders::kGodraysCompositePS, sizeof(shaders::kGodraysCompositePS), nullptr, &compositePs)))
            return false;
        if (FAILED(dev->CreatePixelShader(shaders::kGodraysCompositeMsaaPS, sizeof(shaders::kGodraysCompositeMsaaPS), nullptr, &compositeMsaaPs)))
            return false;
        if (FAILED(dev->CreatePixelShader(shaders::kGodraysReprojectPS, sizeof(shaders::kGodraysReprojectPS), nullptr, &reprojectPs)))
            return false;
        if (FAILED(dev->CreatePixelShader(shaders::kGodraysReprojectMsaaPS, sizeof(shaders::kGodraysReprojectMsaaPS), nullptr, &reprojectMsaaPs)))
            return false;

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(ReprojCB);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&cbd, nullptr, &cb))) return false;

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&sd, &linearSampler))) return false;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (FAILED(dev->CreateSamplerState(&sd, &pointSampler))) return false;

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(dev->CreateBlendState(&bd, &opaqueBlend))) return false;

        // RT0: additive onto sceneRtv (matching GFSDK_GodraysLib); RT1: opaque write to prevDepthRtv.
        bd.IndependentBlendEnable = TRUE;
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        bd.RenderTarget[1].BlendEnable = FALSE;
        bd.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
        if (FAILED(dev->CreateBlendState(&bd, &additiveMrtBlend))) return false;

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.StencilEnable = FALSE;
        if (FAILED(dev->CreateDepthStencilState(&dsd, &noDepthDss))) return false;

        D3D11_RASTERIZER_DESC rsd{};
        rsd.FillMode = D3D11_FILL_SOLID;
        rsd.CullMode = D3D11_CULL_NONE;
        rsd.DepthClipEnable = FALSE;
        if (FAILED(dev->CreateRasterizerState(&rsd, &noCullRs))) return false;

        return true;
    }

    bool EnsureCache(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt) noexcept {
        if (!EnsureDeviceResources(dev)) return false;
        if (cacheTex && cacheRtv && cacheSrv && prevDepthTex && prevDepthRtv && prevDepthSrv &&
            cacheW == w && cacheH == h && cacheFmt == fmt)
            return true;
        prevDepthSrv.Reset();
        prevDepthRtv.Reset();
        prevDepthTex.Reset();
        cacheSrv.Reset();
        cacheRtv.Reset();
        cacheTex.Reset();
        cacheW = cacheH = 0;
        cacheFmt = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &cacheTex))) return false;
        if (FAILED(dev->CreateRenderTargetView(cacheTex.Get(), nullptr, &cacheRtv))) return false;
        if (FAILED(dev->CreateShaderResourceView(cacheTex.Get(), nullptr, &cacheSrv))) return false;

        td.Format = DXGI_FORMAT_R32_FLOAT;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &prevDepthTex))) return false;
        if (FAILED(dev->CreateRenderTargetView(prevDepthTex.Get(), nullptr, &prevDepthRtv))) return false;
        if (FAILED(dev->CreateShaderResourceView(prevDepthTex.Get(), nullptr, &prevDepthSrv))) return false;

        cacheW = w;
        cacheH = h;
        cacheFmt = fmt;
        return true;
    }
};

ReprojState reproj;

bool QueryRtvInfo(ID3D11RenderTargetView* rtv, UINT& w, UINT& h, DXGI_FORMAT& fmt, UINT& samples) noexcept {
    if (!rtv) return false;
    if (rtv == lastRtvKey) {
        w = lastRtvW;
        h = lastRtvH;
        fmt = lastRtvFmt;
        samples = lastRtvSamples;
        return lastRtvValid;
    }
    lastRtvKey = rtv;
    lastRtvValid = false;
    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtv->GetDesc(&rtvDesc);
    if (rtvDesc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D) return false;
    ComPtr<ID3D11Resource> res;
    rtv->GetResource(&res);
    ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex))) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    lastRtvW = td.Width;
    lastRtvH = td.Height;
    lastRtvFmt = (rtvDesc.Format != DXGI_FORMAT_UNKNOWN) ? rtvDesc.Format : td.Format;
    lastRtvSamples = td.SampleDesc.Count;
    lastRtvValid = lastRtvW > 0 && lastRtvH > 0 && lastRtvFmt != DXGI_FORMAT_UNKNOWN;
    w = lastRtvW;
    h = lastRtvH;
    fmt = lastRtvFmt;
    samples = lastRtvSamples;
    return lastRtvValid;
}

bool QuerySrvTexSize(ID3D11ShaderResourceView* srv, UINT& w, UINT& h, bool& isMsaa) noexcept {
    if (!srv) return false;
    if (srv == lastDepthKey) {
        w = lastDepthW;
        h = lastDepthH;
        isMsaa = lastDepthMsaa;
        return lastDepthValid;
    }
    lastDepthKey = srv;
    lastDepthValid = false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    srv->GetDesc(&sd);
    if (sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
        lastDepthMsaa = false;
    } else if (sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS) {
        lastDepthMsaa = true;
    } else {
        return false;
    }
    ComPtr<ID3D11Resource> res;
    srv->GetResource(&res);
    ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex))) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    lastDepthW = td.Width;
    lastDepthH = td.Height;
    lastDepthValid = lastDepthW > 0 && lastDepthH > 0;
    w = lastDepthW;
    h = lastDepthH;
    isMsaa = lastDepthMsaa;
    return lastDepthValid;
}

bool UploadReprojCB(ID3D11DeviceContext* d3dCtx, const ReprojCB& data) noexcept {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3dCtx->Map(reproj.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    std::memcpy(mapped.pData, &data, sizeof(data));
    d3dCtx->Unmap(reproj.cb.Get(), 0);
    return true;
}

// NVGodrays::ApplyLighting calls BSGraphics::Renderer::SetShaders(0,0,0,0) and RendererShadowState::Invalidate
// immediately after GFSDK_GodraysLib_ApplyLighting returns, so we only need to unbind our SRVs/MRT cleanly.
void RunFullscreenPass(ID3D11DeviceContext* d3dCtx,
                       ID3D11RenderTargetView* rtv0, ID3D11RenderTargetView* rtv1,
                       ID3D11PixelShader* ps,
                       ID3D11ShaderResourceView* srv0, ID3D11ShaderResourceView* srv1, ID3D11ShaderResourceView* srv2,
                       UINT vpW, UINT vpH, float blendFactor) noexcept {
    ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
    d3dCtx->PSSetShaderResources(0, 3, nullSrvs);

    ID3D11RenderTargetView* rtvs[2] = {rtv0, rtv1};
    d3dCtx->OMSetRenderTargets(rtv1 ? 2u : 1u, rtvs, nullptr);

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(vpW), static_cast<float>(vpH), 0.0f, 1.0f};
    const float bf[4] = {blendFactor, blendFactor, blendFactor, 1.0f};
    d3dCtx->OMSetBlendState(reproj.additiveMrtBlend.Get(), bf, 0xFFFFFFFFu);
    d3dCtx->OMSetDepthStencilState(reproj.noDepthDss.Get(), 0);
    d3dCtx->RSSetState(reproj.noCullRs.Get());
    d3dCtx->RSSetViewports(1, &vp);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(reproj.vs.Get(), nullptr, 0);
    d3dCtx->GSSetShader(nullptr, nullptr, 0);
    d3dCtx->HSSetShader(nullptr, nullptr, 0);
    d3dCtx->DSSetShader(nullptr, nullptr, 0);
    d3dCtx->PSSetShader(ps, nullptr, 0);

    ID3D11Buffer* cb = reproj.cb.Get();
    d3dCtx->PSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* samps[2] = {reproj.linearSampler.Get(), reproj.pointSampler.Get()};
    d3dCtx->PSSetSamplers(0, 2, samps);
    ID3D11ShaderResourceView* srvs[3] = {srv0, srv1, srv2};
    d3dCtx->PSSetShaderResources(0, 3, srvs);

    d3dCtx->Draw(3, 0);

    d3dCtx->PSSetShaderResources(0, 3, nullSrvs);
    if (rtv1) {
        d3dCtx->OMSetRenderTargets(1, &rtv0, nullptr);
    }
}

std::int32_t GfsdkBeginHook(void* ctx, ID3D11DeviceContext* d3dCtx, const void* viewerDesc,
                            ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* depthSrv,
                            const void* mediumDesc, float distScale, std::uint32_t technique,
                            std::uint32_t bufferSize, bool useTess, std::uint32_t tessQuality) {
    if (viewerDesc) {
        const auto* bytes = static_cast<const std::uint8_t*>(viewerDesc);
        std::memcpy(&activeVpW, bytes + 0x8C, sizeof(activeVpW));
        std::memcpy(&activeVpH, bytes + 0x90, sizeof(activeVpH));
    }
    return origGfsdkBegin(ctx, d3dCtx, viewerDesc, rtv, depthSrv, mediumDesc, distScale, technique, bufferSize, useTess, tessQuality);
}

std::int32_t GfsdkApplyHook(void* ctx, ID3D11DeviceContext* d3dCtx,
                            ID3D11RenderTargetView* sceneRtv, ID3D11ShaderResourceView* sceneDepthSrv,
                            const void* postProcessDesc, std::uint32_t upsampleQuality,
                            float blendFactor, ID3D11BlendState* blendState) {
    const bool doReproject = skipThisFrame;
    skipThisFrame = false;

    const auto n = canSkip ? updateEveryN.load(std::memory_order_relaxed) : 1u;
    const std::uint8_t useFog = postProcessDesc ? static_cast<const std::uint8_t*>(postProcessDesc)[0x10] : 1u;

    if (doReproject) {
        UINT rtW = 0, rtH = 0, rtSamples = 0, depW = 0, depH = 0;
        DXGI_FORMAT rtFmt = DXGI_FORMAT_UNKNOWN;
        bool depMsaa = false;
        if (haveCache && reproj.cacheSrv && reproj.prevDepthSrv && d3dCtx && postProcessDesc &&
            blendState == nullptr && useFog == 0 &&
            QueryRtvInfo(sceneRtv, rtW, rtH, rtFmt, rtSamples) && rtSamples == 1 &&
            rtW == reproj.cacheW && rtH == reproj.cacheH &&
            QuerySrvTexSize(sceneDepthSrv, depW, depH, depMsaa)) {
            const UINT vpW = (cacheVpW > 0 && cacheVpW <= rtW) ? cacheVpW : rtW;
            const UINT vpH = (cacheVpH > 0 && cacheVpH <= rtH) ? cacheVpH : rtH;
            float curVp[16]{};
            std::memcpy(curVp, static_cast<const std::uint8_t*>(postProcessDesc) + 0x20, sizeof(curVp));
            ReprojCB cbData{};
            if (ComputeReprojMatrix(curVp, prevViewProj, cbData.reprojMat)) {
                cbData.uvScale[0] = static_cast<float>(vpW) / static_cast<float>(reproj.cacheW);
                cbData.uvScale[1] = static_cast<float>(vpH) / static_cast<float>(reproj.cacheH);
                cbData.depthUvScale[0] = static_cast<float>(vpW) / static_cast<float>(depW);
                cbData.depthUvScale[1] = static_cast<float>(vpH) / static_cast<float>(depH);
                cbData.uvClampMin[0] = 0.5f / static_cast<float>(vpW);
                cbData.uvClampMin[1] = 0.5f / static_cast<float>(vpH);
                cbData.uvClampMax[0] = 1.0f - cbData.uvClampMin[0];
                cbData.uvClampMax[1] = 1.0f - cbData.uvClampMin[1];
                cbData.texelSize[0] = 1.0f / static_cast<float>(reproj.cacheW);
                cbData.texelSize[1] = 1.0f / static_cast<float>(reproj.cacheH);

                if (UploadReprojCB(d3dCtx, cbData)) {
                    auto* ps = depMsaa ? reproj.reprojectMsaaPs.Get() : reproj.reprojectPs.Get();
                    RunFullscreenPass(d3dCtx, sceneRtv, nullptr, ps,
                                      reproj.cacheSrv.Get(), sceneDepthSrv, reproj.prevDepthSrv.Get(),
                                      vpW, vpH, blendFactor);
                    return 0;
                }
            }
        }
        haveCache = false;
        return origGfsdkApply(ctx, d3dCtx, sceneRtv, sceneDepthSrv, postProcessDesc, upsampleQuality, blendFactor, blendState);
    }

    // Rendered frame (Frame 0): if alternating-frame mode is active, capture pure god-ray inscattering into cacheTex,
    // then composite onto sceneRtv while recording Frame 0 depth into prevDepthTex in the same draw call.
    if (n > 1u && canReproject && d3dCtx && postProcessDesc && blendState == nullptr && useFog == 0) {
        UINT rtW = 0, rtH = 0, rtSamples = 0, depW = 0, depH = 0;
        DXGI_FORMAT rtFmt = DXGI_FORMAT_UNKNOWN;
        bool depMsaa = false;
        if (QueryRtvInfo(sceneRtv, rtW, rtH, rtFmt, rtSamples) && rtSamples == 1 &&
            QuerySrvTexSize(sceneDepthSrv, depW, depH, depMsaa)) {
            ComPtr<ID3D11Device> dev;
            d3dCtx->GetDevice(&dev);
            if (reproj.EnsureCache(dev.Get(), rtW, rtH, rtFmt)) {
                const auto r = origGfsdkApply(ctx, d3dCtx, reproj.cacheRtv.Get(), sceneDepthSrv, postProcessDesc,
                                              upsampleQuality, blendFactor, reproj.opaqueBlend.Get());
                if (r == 0) {
                    std::memcpy(prevViewProj, static_cast<const std::uint8_t*>(postProcessDesc) + 0x20, sizeof(prevViewProj));
                    cacheVpW = (activeVpW > 0 && activeVpW <= rtW) ? activeVpW : rtW;
                    cacheVpH = (activeVpH > 0 && activeVpH <= rtH) ? activeVpH : rtH;
                    ReprojCB cbData{};
                    cbData.depthUvScale[0] = static_cast<float>(cacheVpW) / static_cast<float>(depW);
                    cbData.depthUvScale[1] = static_cast<float>(cacheVpH) / static_cast<float>(depH);
                    if (UploadReprojCB(d3dCtx, cbData)) {
                        haveCache = true;
                        auto* ps = depMsaa ? reproj.compositeMsaaPs.Get() : reproj.compositePs.Get();
                        RunFullscreenPass(d3dCtx, sceneRtv, reproj.prevDepthRtv.Get(), ps,
                                          reproj.cacheSrv.Get(), sceneDepthSrv, nullptr,
                                          cacheVpW, cacheVpH, blendFactor);
                        return r;
                    }
                }
                haveCache = false;
                return r;
            }
        }
    }

    haveCache = false;
    return origGfsdkApply(ctx, d3dCtx, sceneRtv, sceneDepthSrv, postProcessDesc, upsampleQuality, blendFactor, blendState);
}

std::uintptr_t BeginAccumThunk(void* camera, void* rtIdx, void* dsIdx, void* mediumSettings) {
    fl::PollMcmChanges();
    const std::uint32_t n = canSkip ? updateEveryN.load(std::memory_order_relaxed) : 1u;
    const auto now = std::chrono::steady_clock::now();
    const bool frameGap = !haveCallTime || (now - lastCallTime) > std::chrono::milliseconds(250);
    lastCallTime = now;
    haveCallTime = true;

    bool movedFar = false;
    bool turnedFast = false;
    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
    float basis[9]{};
    bool gotCam = false;
    if (camera) {
        const auto* bytes = static_cast<const std::uint8_t*>(camera);
        std::memcpy(&cx, bytes + 0xA0, 4);
        std::memcpy(&cy, bytes + 0xA4, 4);
        std::memcpy(&cz, bytes + 0xA8, 4);
        std::memcpy(basis + 0, bytes + 0x70, 12);
        std::memcpy(basis + 3, bytes + 0x80, 12);
        std::memcpy(basis + 6, bytes + 0x90, 12);
        gotCam = true;
        if (haveCamPose) {
            const float dx = cx - lastCamPos[0], dy = cy - lastCamPos[1], dz = cz - lastCamPos[2];
            movedFar = (dx * dx + dy * dy + dz * dz) > (250.0f * 250.0f);
            // Force fresh render if camera turns more than ~3.5 degrees in one frame (cos(3.5 deg) = 0.99813).
            constexpr float kMinDot = 0.99813f;
            const float d0 = basis[0] * lastCamBasis[0] + basis[1] * lastCamBasis[1] + basis[2] * lastCamBasis[2];
            const float d1 = basis[3] * lastCamBasis[3] + basis[4] * lastCamBasis[4] + basis[5] * lastCamBasis[5];
            const float d2 = basis[6] * lastCamBasis[6] + basis[7] * lastCamBasis[7] + basis[8] * lastCamBasis[8];
            turnedFast = (d0 < kMinDot) || (d1 < kMinDot) || (d2 < kMinDot);
        }
    }

    const bool readyToSkip = canReproject ? (haveValidVolume && haveCache) : haveValidVolume;
    if (n > 1u && readyToSkip && !movedFar && !turnedFast && !frameGap) {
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

    if (gotCam) {
        lastCamPos[0] = cx;
        lastCamPos[1] = cy;
        lastCamPos[2] = cz;
        std::memcpy(lastCamBasis, basis, sizeof(basis));
        haveCamPose = true;
    }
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

    if (sites->beginAccum.site) {
        origGfsdkBegin = reinterpret_cast<GfsdkBeginFn>(
            patch::HookImport("Godrays: GFSDK begin IAT", kGfsdkDll, kGfsdkBeginSym, reinterpret_cast<const void*>(&GfsdkBeginHook)));
        origGfsdkApply = reinterpret_cast<GfsdkApplyFn>(
            patch::HookImport("Godrays: GFSDK apply IAT", kGfsdkDll, kGfsdkApplySym, reinterpret_cast<const void*>(&GfsdkApplyHook)));
        canReproject = (origGfsdkBegin != nullptr && origGfsdkApply != nullptr);
    }

    canSkip = origBegin && origSetupDepth && origDepthGeom && origRenderVol && origEnd;
    updateEveryN.store(GetSettings().godraysUpdateEveryNthFrame, std::memory_order_relaxed);
    installed = origRenderVol != nullptr || origApply != nullptr;
    logger::info("Godrays: installed={} canSkip={} canReproject={} UpdateEveryNthFrame={}",
                 installed, canSkip, canReproject, updateEveryN.load(std::memory_order_relaxed));
    return installed;
}

bool Installed() noexcept { return installed; }
void SetUpdateEveryNthFrame(std::uint32_t n) noexcept { updateEveryN.store(std::clamp(n, 1u, 4u), std::memory_order_relaxed); }
std::uint32_t UpdateEveryNthFrame() noexcept { return updateEveryN.load(std::memory_order_relaxed); }
Stats TakeStats() noexcept { return {renderedCount.exchange(0, std::memory_order_relaxed), reusedCount.exchange(0, std::memory_order_relaxed)}; }
}  // namespace fl::godrays
