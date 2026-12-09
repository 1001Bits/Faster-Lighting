// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "VolumeReach.h"

#include "Census.h"
#include "GpuTimer.h"
#include "Settings.h"
#include "VolumeSum.h"

#include <Windows.h>

#include <mutex>

#include "g_FroxelDeepestCS.h"
#include "g_VolumeFusedFloatCS.h"
#include "g_VolumeFusedFloatLimitCS.h"
#include "g_VolumeFusedHalfCS.h"
#include "g_VolumeFusedHalfLimitCS.h"
#include "g_VolumeLimitCS.h"

namespace fl::reach {
namespace {
namespace W = REX::W32;

template <class T>
void Release(T*& p) noexcept {
    if (p) p->Release();
    p = nullptr;
}

constexpr W::DXGI_FORMAT kR32Float = static_cast<W::DXGI_FORMAT>(41);
constexpr W::DXGI_FORMAT kR16Float = static_cast<W::DXGI_FORMAT>(54);

// SE 1.5.97, from Combined: the renderer object the generate step (FUN_1412dc200) passes to its binding helpers, the helpers,
// the constants step it starts with, and the camera data the constants come from.
void* GameRenderer() noexcept { return reinterpret_cast<void*>(REL::Offset(0x3028490).address()); }
using SetUavFn = void (*)(void* renderer, std::uint32_t slot, void* target);           // 0xD6F1A0
using SetDepthTextureFn = void (*)(void* renderer, std::uint32_t slot, std::uint32_t depthTarget);  // 0xD6F370
using SamplerFn = void (*)(void* renderer, std::uint32_t slot, std::int32_t filter, std::int32_t address);  // 0xD6F310
using SetTextureFn = void (*)(void* renderer, std::uint32_t slot, void* texture);      // 0xD6F220 (1D), 0xD6F260 (3D)
using UploadFn = void (*)(void* renderer, const void* data, std::uint32_t bytes);       // 0xD70050
using ClearSlotFn = void (*)(void* renderer, std::uint32_t slot, void* none);           // 0xD6F1E0 textures, 0xD6F120 UAVs
using FlushFn = void (*)(bool compute);                                                  // 0xD705B0
using ConstantsFn = void (*)(void* descriptor, void* b);                                // 0x12DC510
template <class F>
F Game(std::uintptr_t offset) noexcept {
    return reinterpret_cast<F>(REL::Offset(offset).address());
}
std::uint8_t* PosAdjust() noexcept { return reinterpret_cast<std::uint8_t*>(REL::Offset(0x302820C).address()); }  // 3 floats
// Returns BSGraphics::ViewData* (entry + 0x10) for the given NiCamera from BSGraphics::State::cameraDataCacheA (stride 0x290 on SE/AE).
std::uint8_t* CameraData(const void* camera) noexcept {
    auto* state = RE::BSGraphics::State::GetSingleton();
    if (!state || !camera) return nullptr;
    const auto& cache = state->GetRuntimeData().cameraDataCacheA;
    auto* base = reinterpret_cast<std::uint8_t*>(const_cast<RE::BSGraphics::CameraStateData*>(cache.data()));
    if (!base) return nullptr;
    for (std::uint32_t k = 0; k < cache.size(); ++k) {
        auto* e = base + static_cast<std::size_t>(k) * 0x290;
        if (*reinterpret_cast<const void* const*>(e) == camera) return e + 0x10;
    }
    return nullptr;
}
constexpr std::size_t kViewProj = 0xB0;

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    return renderer ? renderer->GetRuntimeData().context : nullptr;
}

struct Shape {
    std::uint32_t pixelsX, pixelsY, columnsX, columnsY, slices, unused[3];
};

bool wanted = false, ready = false, broken = false;
W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* deepestShader = nullptr;
W::ID3D11ComputeShader* limitShader = nullptr;
W::ID3D11ComputeShader* fusedHalfLimitShader = nullptr;
W::ID3D11ComputeShader* fusedFloatLimitShader = nullptr;
W::ID3D11ComputeShader* fusedHalfShader = nullptr;
W::ID3D11ComputeShader* fusedFloatShader = nullptr;
W::ID3D11Buffer* shapeBuffer = nullptr;
W::ID3D11SamplerState* clamped = nullptr;
W::ID3D11Buffer* deepest = nullptr;
W::ID3D11UnorderedAccessView* deepestUav = nullptr;
W::ID3D11ShaderResourceView* deepestSrv = nullptr;
W::ID3D11Texture2D* limits = nullptr;
W::ID3D11UnorderedAccessView* limitsUav = nullptr;
W::ID3D11ShaderResourceView* limitsSrv = nullptr;
std::uint32_t preparedX = 0, preparedY = 0, lastSlices = 0;
bool limitsValid = false;

struct Pending {
    bool active{};
    void *a{}, *b{}, *c{}, *d{};
    RenderFn original{};
    std::array<std::uint8_t, 64> viewProj{};
    std::array<std::uint8_t, 12> posAdjust{};
} pending;
bool running = false;

std::mutex lock;
struct Counts {
    std::uint64_t deferred{}, ranLate{}, cameraRestored{}, limited{}, notLimited{}, stale{};
} counts;

W::ID3D11UnorderedAccessView* RawUav(W::ID3D11Buffer* buffer, std::uint32_t words) {
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.format = static_cast<W::DXGI_FORMAT>(39);  // R32_TYPELESS
    desc.viewDimension = W::D3D11_UAV_DIMENSION_BUFFER;
    desc.buffer = {0, words, W::D3D11_BUFFER_UAV_FLAG_RAW};
    W::ID3D11UnorderedAccessView* view = nullptr;
    return device->CreateUnorderedAccessView(buffer, &desc, &view) >= 0 ? view : nullptr;
}

bool PrepareShaders(W::ID3D11DeviceContext* context) {
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    if (deepestShader) return true;
    if (device->CreateComputeShader(g_FroxelDeepestCS, sizeof(g_FroxelDeepestCS), nullptr, &deepestShader) < 0 ||
        device->CreateComputeShader(g_VolumeLimitCS, sizeof(g_VolumeLimitCS), nullptr, &limitShader) < 0 ||
        device->CreateComputeShader(g_VolumeFusedHalfLimitCS, sizeof(g_VolumeFusedHalfLimitCS), nullptr, &fusedHalfLimitShader) < 0 ||
        device->CreateComputeShader(g_VolumeFusedFloatLimitCS, sizeof(g_VolumeFusedFloatLimitCS), nullptr, &fusedFloatLimitShader) < 0 ||
        device->CreateComputeShader(g_VolumeFusedHalfCS, sizeof(g_VolumeFusedHalfCS), nullptr, &fusedHalfShader) < 0 ||
        device->CreateComputeShader(g_VolumeFusedFloatCS, sizeof(g_VolumeFusedFloatCS), nullptr, &fusedFloatShader) < 0)
        return false;
    W::D3D11_BUFFER_DESC shapeDesc{sizeof(Shape), W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
    if (device->CreateBuffer(&shapeDesc, nullptr, &shapeBuffer) < 0) return false;
    W::D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.filter = W::D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.addressU = samplerDesc.addressV = samplerDesc.addressW = W::D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.maxAnisotropy = 1;
    samplerDesc.comparisonFunc = W::D3D11_COMPARISON_NEVER;
    samplerDesc.maxLOD = 3.402823466e+38f;
    return device->CreateSamplerState(&samplerDesc, &clamped) >= 0;
}

bool Prepare(W::ID3D11DeviceContext* context, std::uint32_t x, std::uint32_t y) {
    if (!PrepareShaders(context)) return false;
    if (preparedX == x && preparedY == y) return true;
    Release(deepestUav);
    Release(deepestSrv);
    Release(deepest);
    Release(limitsUav);
    Release(limitsSrv);
    Release(limits);
    preparedX = preparedY = 0;
    const std::uint32_t columns = x * y;
    W::D3D11_BUFFER_DESC desc{4 * columns, W::D3D11_USAGE_DEFAULT, W::D3D11_BIND_UNORDERED_ACCESS | W::D3D11_BIND_SHADER_RESOURCE, 0,
                              W::D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    if (device->CreateBuffer(&desc, nullptr, &deepest) < 0 || !(deepestUav = RawUav(deepest, columns))) return false;
    W::D3D11_SHADER_RESOURCE_VIEW_DESC rawSrv{};
    rawSrv.format = static_cast<W::DXGI_FORMAT>(39);  // R32_TYPELESS
    rawSrv.viewDimension = W::D3D11_SRV_DIMENSION_BUFFEREX;
    rawSrv.bufferEx = {0, columns, W::D3D11_BUFFEREX_SRV_FLAG_RAW};
    if (device->CreateShaderResourceView(deepest, &rawSrv, &deepestSrv) < 0) return false;
    W::D3D11_TEXTURE2D_DESC limitDesc{};
    limitDesc.width = x;
    limitDesc.height = y;
    limitDesc.mipLevels = 1;
    limitDesc.arraySize = 1;
    limitDesc.format = static_cast<W::DXGI_FORMAT>(42);  // R32_UINT
    limitDesc.sampleDesc = {1, 0};
    limitDesc.usage = W::D3D11_USAGE_DEFAULT;
    limitDesc.bindFlags = W::D3D11_BIND_UNORDERED_ACCESS | W::D3D11_BIND_SHADER_RESOURCE;
    if (device->CreateTexture2D(&limitDesc, nullptr, &limits) < 0 || device->CreateUnorderedAccessView(limits, nullptr, &limitsUav) < 0 ||
        device->CreateShaderResourceView(limits, nullptr, &limitsSrv) < 0)
        return false;
    preparedX = x, preparedY = y;
    return true;
}

// Compute + OM state guard used around MakeLimits (unbinds depth DSV so we can read depth SRV, then restores both).
struct SavedLimitsState {
    W::ID3D11ComputeShader* shader{};
    std::array<W::ID3D11ShaderResourceView*, 2> srvs{};
    W::ID3D11UnorderedAccessView* uav{};
    W::ID3D11Buffer* constants{};
    W::ID3D11SamplerState* sampler{};
    std::array<W::ID3D11RenderTargetView*, 8> rtvs{};
    W::ID3D11DepthStencilView* dsv{};
    explicit SavedLimitsState(W::ID3D11DeviceContext* c) : context(c) {
        context->CSGetShader(&shader, nullptr, nullptr);
        context->CSGetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSGetUnorderedAccessViews(0, 1, &uav);
        context->CSGetConstantBuffers(0, 1, &constants);
        context->CSGetSamplers(0, 1, &sampler);
        context->OMGetRenderTargets(static_cast<std::uint32_t>(rtvs.size()), rtvs.data(), &dsv);
        if (dsv) context->OMSetRenderTargets(static_cast<std::uint32_t>(rtvs.size()), rtvs.data(), nullptr);
    }
    ~SavedLimitsState() {
        W::ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetSamplers(0, 1, &sampler);
        context->CSSetShader(shader, nullptr, 0);
        if (dsv) context->OMSetRenderTargets(static_cast<std::uint32_t>(rtvs.size()), rtvs.data(), dsv);
        Release(shader);
        for (auto*& s : srvs) Release(s);
        Release(uav);
        Release(constants);
        Release(sampler);
        for (auto*& r : rtvs) Release(r);
        Release(dsv);
    }
    W::ID3D11DeviceContext* context;
};

// Detects the accumulation volume's UAV format (R16F vs R32F), cached per UAV pointer.
bool VolumeFormatIsHalf(bool& half) noexcept {
    static W::ID3D11UnorderedAccessView* cachedUav = nullptr;
    static W::DXGI_FORMAT cachedFmt = static_cast<W::DXGI_FORMAT>(0);
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (!renderer) return false;
    const auto& a = renderer->GetRendererData().texture3DRenderTargets[RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION];
    auto* uav = reinterpret_cast<W::ID3D11UnorderedAccessView*>(a.unk08);
    if (!uav) return false;
    if (uav != cachedUav) {
        W::D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
        uav->GetDesc(&desc);
        cachedUav = uav;
        cachedFmt = desc.format;
    }
    if (cachedFmt != kR16Float && cachedFmt != kR32Float) return false;
    half = cachedFmt == kR16Float;
    return true;
}

bool MakeLimits(W::ID3D11DeviceContext* context, void* descriptor) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (!renderer || !descriptor) return false;
    const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    auto* table = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(descriptor) + 0x78);
    auto* tableSrv = table ? *reinterpret_cast<W::ID3D11ShaderResourceView**>(table + 0x10) : nullptr;
    if (!depth.texture || !depth.depthSRV || !tableSrv) return false;
    std::uint32_t drawnW = 0, drawnH = 0;
    if (!census::DrawnSize(drawnW, drawnH)) return false;
    const auto* d = static_cast<const std::uint8_t*>(descriptor);
    const auto x = *reinterpret_cast<const std::uint32_t*>(d + 0x30), y = *reinterpret_cast<const std::uint32_t*>(d + 0x34),
               z = *reinterpret_cast<const std::uint32_t*>(d + 0x38);
    if (!x || !y || !z) return false;
    if (!Prepare(context, x, y)) {
        logger::info("Volumetric skip unseen: could not make its resources; off");
        broken = true;
        return false;
    }
    const Shape shape{drawnW, drawnH, x, y, z, {}};
    W::D3D11_MAPPED_SUBRESOURCE mapped{};
    if (context->Map(shapeBuffer, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &mapped) < 0) return false;
    std::memcpy(mapped.data, &shape, sizeof(shape));
    context->Unmap(shapeBuffer, 0);
    gpu::Begin(gpu::Span::VolumeGenerate);  // include depth-limit prepass in volumetric timing so reports stay honest
    {
        SavedLimitsState saved(context);
        const std::array<W::ID3D11ShaderResourceView*, 2> inputs{depth.depthSRV, tableSrv};
        context->CSSetUnorderedAccessViews(0, 1, &deepestUav, nullptr);
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(inputs.size()), inputs.data());
        context->CSSetConstantBuffers(0, 1, &shapeBuffer);
        context->CSSetSamplers(0, 1, &clamped);
        context->CSSetShader(deepestShader, nullptr, 0);
        context->Dispatch((x + 7) / 8, (y + 7) / 8, 1);
        W::ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        const std::array<W::ID3D11ShaderResourceView*, 2> columns{deepestSrv, nullptr};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(columns.size()), columns.data());
        context->CSSetUnorderedAccessViews(0, 1, &limitsUav, nullptr);
        context->CSSetShader(limitShader, nullptr, 0);
        context->Dispatch((x + 7) / 8, (y + 7) / 8, 1);
    }
    gpu::End();
    lastSlices = z;
    return true;
}

void RunPending() {
    auto p = pending;
    pending.active = false;
    auto* context = Context();
    limitsValid = !broken && context && MakeLimits(context, p.a);
    auto* camera = CameraData(p.b);
    std::array<std::uint8_t, 64> nowViewProj{};
    std::array<std::uint8_t, 12> nowPos{};
    if (camera) std::memcpy(nowViewProj.data(), camera + kViewProj, nowViewProj.size());
    std::memcpy(nowPos.data(), PosAdjust(), nowPos.size());
    const bool restore = camera && (nowViewProj != p.viewProj || nowPos != p.posAdjust);
    if (restore) {
        std::memcpy(camera + kViewProj, p.viewProj.data(), p.viewProj.size());
        std::memcpy(PosAdjust(), p.posAdjust.data(), p.posAdjust.size());
    }
    running = limitsValid;
    volume::SetLimits(limitsValid ? limitsSrv : nullptr);
    volume::SetFusedDone(false);
    p.original(p.a, p.b, p.c, p.d);
    volume::SetFusedDone(false);
    volume::SetLimits(nullptr);
    running = false;
    if (restore) {
        std::memcpy(camera + kViewProj, nowViewProj.data(), nowViewProj.size());
        std::memcpy(PosAdjust(), nowPos.data(), nowPos.size());
    }
    std::scoped_lock guard(lock);
    ++counts.ranLate;
    counts.cameraRestored += restore;
    if (limitsValid) ++counts.limited;
    else ++counts.notLimited;
}
}  // namespace

bool Wanted() {
    const auto& s = GetSettings();
    if (s.volumetricSkipUnseen <= 0) return false;
    if (REL::Module::IsVR() || REL::Module::get().version() != REL::Version(1, 5, 97, 0)) {
        logger::info("Volumetric skip unseen: Skyrim SE 1.5.97 only for now; off");
        return false;
    }
    if (s.volumetricEvery > 1 || s.volumetricSinglePassSum != 1) {
        logger::info("Volumetric skip unseen: needs UpdateEveryNthFrame=1 and SinglePassSum=1; off");
        return false;
    }
    wanted = true;
    return true;
}

void Enable(bool hooksReady) {
    ready = wanted && hooksReady;
    if (wanted)
        logger::info("Volumetric skip unseen {}", ready ? "installed (SE 1.5.97, fused generate+sum)" : "NOT installed (the depth-pass or generate hook failed)");
}

bool Defer(void* settings, void* b, void* c, void* d, RenderFn original) {
    if (!ready || broken || !original || volume::OthersSumTheVolume()) {
        limitsValid = false;
        pending.active = false;
        return false;
    }
    const auto& s = GetSettings();
    if (s.volumetricSinglePassSum != 1 || !s.volumetricSkipUnseenOn) {
        limitsValid = false;
        pending.active = false;
        return false;
    }
    if (pending.active) {
        // Depth pass never ran last frame (e.g., cell transition/menu): discard stale pointers instead of replaying them.
        pending.active = false;
        std::scoped_lock guard(lock);
        ++counts.stale;
    }
    auto* camera = CameraData(b);
    if (!camera) return false;
    limitsValid = false;
    pending.active = true;
    pending.a = settings, pending.b = b, pending.c = c, pending.d = d;
    pending.original = original;
    std::memcpy(pending.viewProj.data(), camera + kViewProj, pending.viewProj.size());
    std::memcpy(pending.posAdjust.data(), PosAdjust(), pending.posAdjust.size());
    std::scoped_lock guard(lock);
    ++counts.deferred;
    return true;
}

void AfterDepth() {
    if (pending.active) RunPending();
}

void OnPresent() noexcept {
    if (pending.active) {
        pending.active = false;
        std::scoped_lock guard(lock);
        ++counts.stale;
    }
}

bool Generate(void* descriptor, void* b) {
    if (!descriptor || broken || volume::OthersSumTheVolume()) return false;
    const bool useLimit = running && limitsValid && limitsSrv != nullptr;
    const bool useFullFused = !useLimit && GetSettings().volumetricSinglePassSum == 1;
    if (!useLimit && !useFullFused) return false;
    auto* context = Context();
    if (!context) return false;
    bool half = true;
    if (!VolumeFormatIsHalf(half) || !PrepareShaders(context)) return false;
    const auto* desc = static_cast<const std::uint8_t*>(descriptor);
    const auto x = *reinterpret_cast<const std::uint32_t*>(desc + 0x30);
    const auto y = *reinterpret_cast<const std::uint32_t*>(desc + 0x34);
    const auto coveredX = (x >> 5) << 5;
    const auto coveredY = (y >> 5) << 5;
    if (!coveredX || !coveredY) return false;

    // Mirror FUN_1412dc200's exact game state-cache bindings, then dispatch our fused Generate+Sum column-walking shader.
    auto* r = GameRenderer();
    auto* descMut = static_cast<std::uint8_t*>(descriptor);
    Game<ConstantsFn>(0x12DC510)(descriptor, b);
    auto* accumulation = reinterpret_cast<void*>(REL::Offset(0x302ABA8).address());
    auto* copy = reinterpret_cast<void*>(REL::Offset(0x302ABC8).address());
    *reinterpret_cast<void**>(descMut + 0x68) = accumulation;
    Game<SetUavFn>(0xD6F1A0)(r, 0, accumulation);
    *reinterpret_cast<void**>(descMut + 0x70) = copy;
    Game<SetUavFn>(0xD6F1A0)(r, 1, copy);
    Game<SetDepthTextureFn>(0xD6F370)(r, 0, 2);
    Game<SetDepthTextureFn>(0xD6F370)(r, 1, 3);
    Game<SamplerFn>(0xD6F310)(r, 0, 0, 0);
    Game<SamplerFn>(0xD6F310)(r, 1, 0, 1);
    Game<SetTextureFn>(0xD6F220)(r, 2, *reinterpret_cast<void**>(descMut + 0x80));
    Game<SamplerFn>(0xD6F310)(r, 2, 0, 1);
    Game<SetTextureFn>(0xD6F260)(r, 3, *reinterpret_cast<void**>(descMut + 0x60));
    Game<SamplerFn>(0xD6F310)(r, 3, 5, 1);
    Game<UploadFn>(0xD70050)(r, reinterpret_cast<const void*>(REL::Offset(0x3232F10).address()), 0x180);
    Game<FlushFn>(0xD705B0)(true);

    // Save/restore the slots we touch (b0, t4 when limited, and CS). FUN_140d70050 updates DAT_143027e80 without binding
    // it to CS b0 (the game's BSComputeShader::Dispatch normally binds it), so bind DAT_143027e80 to b0 explicitly.
    auto* cb0 = *reinterpret_cast<W::ID3D11Buffer**>(REL::Offset(0x3027E80).address());
    if (!cb0) return false;
    W::ID3D11Buffer* oldCb = nullptr;
    W::ID3D11ShaderResourceView* oldT4 = nullptr;
    W::ID3D11ComputeShader* oldCs = nullptr;
    context->CSGetConstantBuffers(0, 1, &oldCb);
    if (useLimit) context->CSGetShaderResources(4, 1, &oldT4);
    context->CSGetShader(&oldCs, nullptr, nullptr);
    context->CSSetConstantBuffers(0, 1, &cb0);
    if (useLimit) {
        W::ID3D11ShaderResourceView* limitSrv = limitsSrv;
        context->CSSetShaderResources(4, 1, &limitSrv);
    }
    auto* cs = useLimit ? (half ? fusedHalfLimitShader : fusedFloatLimitShader) : (half ? fusedHalfShader : fusedFloatShader);
    context->CSSetShader(cs, nullptr, 0);
    context->Dispatch(coveredX >> 3, coveredY >> 3, 1);
    context->CSSetConstantBuffers(0, 1, &oldCb);
    Release(oldCb);
    if (useLimit) {
        context->CSSetShaderResources(4, 1, &oldT4);
        Release(oldT4);
    }
    context->CSSetShader(oldCs, nullptr, 0);
    Release(oldCs);

    // The game's own generate epilogue, then tell VolumeSum the accumulation volume is already summed.
    for (std::uint32_t slot = 0; slot < 4; ++slot) Game<ClearSlotFn>(0xD6F1E0)(r, slot, nullptr);
    Game<ClearSlotFn>(0xD6F120)(r, 1, nullptr);
    volume::SetFusedDone(true);
    return true;
}

W::ID3D11ShaderResourceView* Limits() noexcept { return limitsValid ? limitsSrv : nullptr; }
std::uint32_t LastSlices() noexcept { return lastSlices; }

void Report() {
    if (!ready) return;
    Counts c;
    {
        std::scoped_lock guard(lock);
        c = counts;
        counts = {};
    }
    if (!c.deferred && !c.ranLate) return;
    logger::info("Volumetric skip unseen: {} builds after the depth pass ({} column-limited, {} whole), camera data put back for {}, "
                 "{} without a depth pass",
                 c.ranLate, c.limited, c.notLimited, c.cameraRestored, c.stale);
}
}  // namespace fl::reach
