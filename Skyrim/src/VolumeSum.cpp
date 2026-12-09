// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "VolumeSum.h"

#include "GpuTimer.h"
#include "Menu.h"
#include "Patch.h"
#include "Settings.h"

#include <Windows.h>

#include <mutex>

#include "g_VolumeCheckCS.h"
#include "g_VolumeFusedFloatCS.h"
#include "g_VolumeFusedHalfCS.h"
#include "g_VolumeSumCS.h"
#include "g_VolumeSumHalfCS.h"
#include "g_VolumeSumHalfInPlaceCS.h"
#include "g_VolumeSumHalfInPlaceNoCopyCS.h"
#include "g_VolumeSumInPlaceCS.h"
#include "g_VolumeSumInPlaceNoCopyCS.h"
#include "g_VolumeSumHalfInPlaceLimitCS.h"
#include "g_VolumeSumHalfLimitCS.h"
#include "g_VolumeSumInPlaceLimitCS.h"
#include "g_VolumeSumLimitCS.h"

namespace fl::volume {
namespace {
namespace W = REX::W32;

using SumFn = void (*)(void* descriptor, void* b);
SumFn originalSum = nullptr;

// The game's compute-state cache (SE 1.5.97 and VR 1.4.15, from Combined): sampler modes, the UAV slots, and the flush to the device.
using SamplerFn = void (*)(void* renderer, std::uint32_t slot, std::int32_t filter, std::int32_t address);
using SlotFn = void (*)(void* renderer, std::uint32_t slot, void* target);
using FlushFn = void (*)(bool compute);
void* GameRenderer() noexcept { return reinterpret_cast<void*>(REL::Offset(REL::Module::IsVR() ? 0x3181700 : 0x3028490).address()); }
void SetSampler(std::uint32_t slot, std::int32_t filter, std::int32_t address) noexcept {
    reinterpret_cast<SamplerFn>(REL::Offset(REL::Module::IsVR() ? 0xDC15E0 : 0xD6F310).address())(GameRenderer(), slot, filter, address);
}
void ClearUav(std::uint32_t slot) noexcept {
    reinterpret_cast<SlotFn>(REL::Offset(REL::Module::IsVR() ? 0xDC13F0 : 0xD6F120).address())(GameRenderer(), slot, nullptr);
}
void Flush() noexcept { reinterpret_cast<FlushFn>(REL::Offset(REL::Module::IsVR() ? 0xDC2E70 : 0xD705B0).address())(true); }
bool hooked = false, timed = false;

// What one sum covers: the columns of the game's 32 x 32 thread groups and its slice count (descriptor +0x30/+0x34/+0x38).
struct Shape {
    std::uint32_t coveredX, coveredY, depth, oddDepth;
};

constexpr W::DXGI_FORMAT kR32Float = static_cast<W::DXGI_FORMAT>(41);
constexpr W::DXGI_FORMAT kR16Float = static_cast<W::DXGI_FORMAT>(54);

template <class T>
void Release(T*& p) noexcept {
    if (p) p->Release();
    p = nullptr;
}

// The two volumes (Renderer::texture3DRenderTargets[0] and [1]: UAV at +0x08, SRV at +0x10), with their resources.
struct Volumes {
    W::ID3D11UnorderedAccessView* accUav{};
    W::ID3D11ShaderResourceView* accSrv{};
    W::ID3D11UnorderedAccessView* copyUav{};
    W::ID3D11ShaderResourceView* copySrv{};
    W::ID3D11Resource* acc{};
    W::ID3D11Resource* copy{};
    ~Volumes() {
        Release(acc);
        Release(copy);
    }
};
bool Fetch(Volumes& v) noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (!renderer) return false;
    const auto& targets = renderer->GetRendererData().texture3DRenderTargets;
    const auto& a = targets[RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION];
    const auto& c = targets[RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION_COPY];
    v.accUav = reinterpret_cast<W::ID3D11UnorderedAccessView*>(a.unk08);
    v.accSrv = reinterpret_cast<W::ID3D11ShaderResourceView*>(a.unk10);
    v.copyUav = reinterpret_cast<W::ID3D11UnorderedAccessView*>(c.unk08);
    v.copySrv = reinterpret_cast<W::ID3D11ShaderResourceView*>(c.unk10);
    if (!v.accUav || !v.accSrv || !v.copySrv) return false;
    v.accSrv->GetResource(&v.acc);
    v.copySrv->GetResource(&v.copy);
    return v.acc && v.copy;
}

W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* sumShader = nullptr;            // for the volume's format: density from a shader resource, one volume written
W::ID3D11ComputeShader* inPlaceShader = nullptr;        // in place, writing both volumes (used in Check mode)
W::ID3D11ComputeShader* inPlaceNoCopyShader = nullptr;  // in place, writing accumulation volume only (production: Copy SRV is unread)
W::ID3D11ComputeShader* checkShader = nullptr;
W::ID3D11ComputeShader* sumLimitShader = nullptr;       // the same two, stopping each column at its slice count (VolumeReach)
W::ID3D11ComputeShader* inPlaceLimitShader = nullptr;
W::ID3D11ComputeShader* fusedShader = nullptr;          // AE fused Generate+Sum (column-walking, matches VolumeReach on SE)
W::ID3D11Buffer* fusedConstantsBuffer = nullptr;        // 0x180-byte CB0 mirror for AE fused Generate+Sum
FlushFn aeFlushPendingState = nullptr;                  // resolved from BuildVolumetricLightingVolume+0x38F on AE
const void* aeGenConstants = nullptr;                   // resolved from BuildVolumetricLightingVolume+0x2E5 on AE
W::ID3D11ShaderResourceView* columnLimits = nullptr;    // set by VolumeReach while its deferred build runs
bool fusedDone = false;                                 // set by VolumeReach when fused Generate+Sum already wrote the summed volume
W::ID3D11Buffer* shapeBuffer = nullptr;
W::ID3D11ShaderResourceView* preparedFor = nullptr;  // the accumulation SRV the setup saw (a new one: the game rebuilt the volumes)
W::D3D11_TEXTURE3D_DESC volumeDesc{};
bool broken = false;

// Check mode: the density saved before the game's sum, our sums from it, the differing-cell counts and their read-back ring.
W::ID3D11Texture3D* savedDensity = nullptr;
W::ID3D11ShaderResourceView* savedDensitySrv = nullptr;
W::ID3D11Texture3D* expected = nullptr;
W::ID3D11ShaderResourceView* expectedSrv = nullptr;
W::ID3D11UnorderedAccessView* expectedUav = nullptr;
W::ID3D11Texture3D* expectedCopy = nullptr;  // our copy volume, made the way the plugin makes it
W::ID3D11ShaderResourceView* expectedCopySrv = nullptr;
W::ID3D11UnorderedAccessView* expectedCopyUav = nullptr;
W::ID3D11Buffer* differ = nullptr;
W::ID3D11UnorderedAccessView* differUav = nullptr;
struct Readback {
    W::ID3D11Buffer* buffer{};
    std::uint64_t cells{};
    bool pending{};
};
std::array<Readback, 4> readbacks{};
std::size_t nextReadback = 0;
std::mutex checkLock;
std::uint64_t checkFrames = 0, checkCells = 0, accDiffer = 0, copyDiffer = 0, checkSkipped = 0;
// The sum's CPU time on the render thread (whichever sum runs), for the census.
std::uint64_t sumCalls = 0, sumTicks = 0;

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    return renderer ? renderer->GetRuntimeData().context : nullptr;
}

void ReleaseCheck() noexcept {
    Release(savedDensitySrv);
    Release(savedDensity);
    Release(expectedSrv);
    Release(expectedUav);
    Release(expected);
    Release(expectedCopySrv);
    Release(expectedCopyUav);
    Release(expectedCopy);
    Release(differUav);
    Release(differ);
    for (auto& r : readbacks) {
        Release(r.buffer);
        r.pending = false;
    }
}

bool PrepareCheck(const Volumes& v) {
    W::D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    v.accSrv->GetDesc(&srvDesc);
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    v.accUav->GetDesc(&uavDesc);
    auto desc = volumeDesc;
    desc.usage = W::D3D11_USAGE_DEFAULT;
    desc.cpuAccessFlags = 0;
    desc.miscFlags = 0;
    desc.bindFlags = W::D3D11_BIND_SHADER_RESOURCE;
    if (device->CreateTexture3D(&desc, nullptr, &savedDensity) < 0 ||
        device->CreateShaderResourceView(savedDensity, &srvDesc, &savedDensitySrv) < 0)
        return false;
    desc.bindFlags = W::D3D11_BIND_SHADER_RESOURCE | W::D3D11_BIND_UNORDERED_ACCESS;
    if (device->CreateTexture3D(&desc, nullptr, &expected) < 0 || device->CreateShaderResourceView(expected, &srvDesc, &expectedSrv) < 0 ||
        device->CreateUnorderedAccessView(expected, &uavDesc, &expectedUav) < 0)
        return false;
    if (device->CreateTexture3D(&desc, nullptr, &expectedCopy) < 0 || device->CreateShaderResourceView(expectedCopy, &srvDesc, &expectedCopySrv) < 0 ||
        device->CreateUnorderedAccessView(expectedCopy, &uavDesc, &expectedCopyUav) < 0)
        return false;
    W::D3D11_BUFFER_DESC bufferDesc{16, W::D3D11_USAGE_DEFAULT, W::D3D11_BIND_UNORDERED_ACCESS, 0, W::D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    if (device->CreateBuffer(&bufferDesc, nullptr, &differ) < 0) return false;
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC rawDesc{};
    rawDesc.format = static_cast<W::DXGI_FORMAT>(39);  // R32_TYPELESS
    rawDesc.viewDimension = W::D3D11_UAV_DIMENSION_BUFFER;
    rawDesc.buffer = {0, 4, W::D3D11_BUFFER_UAV_FLAG_RAW};
    if (device->CreateUnorderedAccessView(differ, &rawDesc, &differUav) < 0) return false;
    W::D3D11_BUFFER_DESC stagingDesc{16, W::D3D11_USAGE_STAGING, 0, W::D3D11_CPU_ACCESS_READ, 0, 0};
    for (auto& r : readbacks)
        if (device->CreateBuffer(&stagingDesc, nullptr, &r.buffer) < 0) return false;
    return true;
}

// Checks the volumes' format once per volume set and makes what the chosen mode needs. False: the game's own sum runs.
bool Prepare(W::ID3D11DeviceContext* context, const Volumes& v, std::int32_t mode) {
    if (preparedFor == v.accSrv) return true;
    ReleaseCheck();
    preparedFor = nullptr;
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    W::ID3D11Texture3D* texture = nullptr;
    if (v.acc->QueryInterface(W::IID_ID3D11Texture3D, reinterpret_cast<void**>(&texture)) < 0 || !texture) return false;
    texture->GetDesc(&volumeDesc);
    texture->Release();
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    v.accUav->GetDesc(&uavDesc);
    const bool half = uavDesc.format == kR16Float;
    logger::info("Volumetric single-pass sum: volume {}x{}x{}, format {} (view {})", volumeDesc.width, volumeDesc.height, volumeDesc.depth,
                 static_cast<std::uint32_t>(volumeDesc.format), static_cast<std::uint32_t>(uavDesc.format));
    if (uavDesc.format != kR32Float && !half) {
        logger::info("Volumetric single-pass sum: this volume format is not handled; the game's own sum runs");
        broken = true;
        return false;
    }
    Release(sumShader);
    Release(inPlaceShader);
    Release(inPlaceNoCopyShader);
    Release(sumLimitShader);
    Release(inPlaceLimitShader);
    Release(fusedShader);
    const bool made = half ? device->CreateComputeShader(g_VolumeSumHalfCS, sizeof(g_VolumeSumHalfCS), nullptr, &sumShader) >= 0
                           : device->CreateComputeShader(g_VolumeSumCS, sizeof(g_VolumeSumCS), nullptr, &sumShader) >= 0;
    if (!made) return false;
    if (half) device->CreateComputeShader(g_VolumeFusedHalfCS, sizeof(g_VolumeFusedHalfCS), nullptr, &fusedShader);
    else device->CreateComputeShader(g_VolumeFusedFloatCS, sizeof(g_VolumeFusedFloatCS), nullptr, &fusedShader);
    if (!fusedConstantsBuffer) {
        W::D3D11_BUFFER_DESC cbDesc{0x180, W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&cbDesc, nullptr, &fusedConstantsBuffer);
    }
    if (half) device->CreateComputeShader(g_VolumeSumHalfLimitCS, sizeof(g_VolumeSumHalfLimitCS), nullptr, &sumLimitShader);
    else device->CreateComputeShader(g_VolumeSumLimitCS, sizeof(g_VolumeSumLimitCS), nullptr, &sumLimitShader);
    // In place reads the density through the accumulation volume's unordered-access view: typed loads of R32F always work,
    // of R16F only where the graphics card supports them. Otherwise the sum reads the copy volume and writes the accumulation volume.
    struct {
        W::DXGI_FORMAT format;
        std::uint32_t support;
    } typed{uavDesc.format, 0};
    const bool typedLoads = !half || (device->CheckFeatureSupport(W::D3D11_FEATURE_FORMAT_SUPPORT2, &typed, sizeof(typed)) >= 0 &&
                                      (typed.support & W::D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0);
    if (typedLoads && v.copyUav) {
        if (half) {
            device->CreateComputeShader(g_VolumeSumHalfInPlaceCS, sizeof(g_VolumeSumHalfInPlaceCS), nullptr, &inPlaceShader);
            device->CreateComputeShader(g_VolumeSumHalfInPlaceNoCopyCS, sizeof(g_VolumeSumHalfInPlaceNoCopyCS), nullptr, &inPlaceNoCopyShader);
            device->CreateComputeShader(g_VolumeSumHalfInPlaceLimitCS, sizeof(g_VolumeSumHalfInPlaceLimitCS), nullptr, &inPlaceLimitShader);
        } else {
            device->CreateComputeShader(g_VolumeSumInPlaceCS, sizeof(g_VolumeSumInPlaceCS), nullptr, &inPlaceShader);
            device->CreateComputeShader(g_VolumeSumInPlaceNoCopyCS, sizeof(g_VolumeSumInPlaceNoCopyCS), nullptr, &inPlaceNoCopyShader);
            device->CreateComputeShader(g_VolumeSumInPlaceLimitCS, sizeof(g_VolumeSumInPlaceLimitCS), nullptr, &inPlaceLimitShader);
        }
    }
    logger::info("Volumetric single-pass sum: {}", inPlaceNoCopyShader ? "in place (accumulation volume only)" : "from copy volume (no copy-back)");
    if (!shapeBuffer) {
        W::D3D11_BUFFER_DESC desc{16, W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (device->CreateBuffer(&desc, nullptr, &shapeBuffer) < 0) return false;
    }
    if (mode == 2) {
        if (!checkShader && device->CreateComputeShader(g_VolumeCheckCS, sizeof(g_VolumeCheckCS), nullptr, &checkShader) < 0) return false;
        if (!PrepareCheck(v)) {
            ReleaseCheck();
            return false;
        }
    }
    preparedFor = v.accSrv;
    return true;
}

// The compute stage's bindings this module touches, put back afterwards so the game's state cache still matches the device.
struct SavedState {
    W::ID3D11ComputeShader* shader{};
    std::array<W::ID3D11ShaderResourceView*, 4> srvs{};
    std::array<W::ID3D11UnorderedAccessView*, 2> uavs{};
    W::ID3D11Buffer* constants{};
    explicit SavedState(W::ID3D11DeviceContext* c) : context(c) {
        context->CSGetShader(&shader, nullptr, nullptr);
        context->CSGetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSGetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data());
        context->CSGetConstantBuffers(0, 1, &constants);
    }
    ~SavedState() {
        const std::array<W::ID3D11UnorderedAccessView*, 2> none{};
        context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(none.size()), none.data(), nullptr);  // so the saved views can bind
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data(), nullptr);
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetShader(shader, nullptr, 0);
        Release(shader);
        for (auto*& s : srvs) Release(s);
        for (auto*& u : uavs) Release(u);
        Release(constants);
    }
    W::ID3D11DeviceContext* context;
};

bool SetShape(W::ID3D11DeviceContext* context, const Shape& shape) noexcept {
    W::D3D11_MAPPED_SUBRESOURCE mapped{};
    if (context->Map(shapeBuffer, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &mapped) < 0) return false;
    std::memcpy(mapped.data, &shape, sizeof(shape));
    context->Unmap(shapeBuffer, 0);
    return true;
}

// Our sum: density from `source`, running sums into `target` (unordered-access views first, so the source can bind).
void RunSum(W::ID3D11DeviceContext* context, const Shape& shape, W::ID3D11ShaderResourceView* source, W::ID3D11UnorderedAccessView* target) {
    const std::array<W::ID3D11UnorderedAccessView*, 2> uavs{target, nullptr};
    context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data(), nullptr);
    const std::array<W::ID3D11ShaderResourceView*, 4> srvs{source, nullptr, nullptr, nullptr};
    context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
    context->CSSetConstantBuffers(0, 1, &shapeBuffer);
    context->CSSetShader(sumShader, nullptr, 0);
    context->Dispatch((shape.coveredX + 7) / 8, (shape.coveredY + 7) / 8, 1);
}

void Harvest(W::ID3D11DeviceContext* context) {
    for (auto& r : readbacks) {
        if (!r.pending) continue;
        W::D3D11_MAPPED_SUBRESOURCE mapped{};
        if (context->Map(r.buffer, 0, W::D3D11_MAP_READ, 0x100000L /* DO_NOT_WAIT */, &mapped) < 0) continue;
        std::array<std::uint32_t, 4> counts{};
        std::memcpy(counts.data(), mapped.data, sizeof(counts));
        context->Unmap(r.buffer, 0);
        r.pending = false;
        std::scoped_lock guard(checkLock);
        ++checkFrames;
        checkCells += r.cells;
        accDiffer += counts[0];
        copyDiffer += counts[1];
    }
}

void Check(W::ID3D11DeviceContext* context, const Shape& shape, const Volumes& v) {
    Harvest(context);
    auto& slot = readbacks[nextReadback];
    if (slot.pending) {  // the read-back ring is full; this frame goes unchecked
        std::scoped_lock guard(checkLock);
        ++checkSkipped;
        return;
    }
    SavedState saved(context);
    // Our two volumes from the saved density, made the way SumVolumes makes them (in place, or one volume and a copy).
    context->CopyResource(expectedCopy, savedDensity);
    if (inPlaceShader) {
        context->CopyResource(expected, savedDensity);
        const std::array<W::ID3D11ShaderResourceView*, 4> none{};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(none.size()), none.data());
        const std::array<W::ID3D11UnorderedAccessView*, 2> targets{expectedUav, expectedCopyUav};
        context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(targets.size()), targets.data(), nullptr);
        context->CSSetConstantBuffers(0, 1, &shapeBuffer);
        context->CSSetShader(inPlaceShader, nullptr, 0);
        context->Dispatch((shape.coveredX + 7) / 8, (shape.coveredY + 7) / 8, 1);
    } else {
        RunSum(context, shape, savedDensitySrv, expectedUav);
        const W::D3D11_BOX box{0, 0, 0, shape.coveredX, shape.coveredY, shape.depth - shape.oddDepth};
        if (box.back > box.front) context->CopySubresourceRegion(expectedCopy, 0, 0, 0, 0, expected, 0, &box);
    }
    const std::uint32_t zeros[4]{};
    context->ClearUnorderedAccessViewUint(differUav, zeros);
    const std::array<W::ID3D11UnorderedAccessView*, 2> uavs{differUav, nullptr};
    context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data(), nullptr);
    const std::array<W::ID3D11ShaderResourceView*, 4> srvs{expectedSrv, v.accSrv, v.copySrv, expectedCopySrv};
    context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
    context->CSSetShader(checkShader, nullptr, 0);
    context->Dispatch((shape.coveredX + 7) / 8, (shape.coveredY + 7) / 8, shape.depth);
    context->CopyResource(slot.buffer, differ);
    slot.cells = static_cast<std::uint64_t>(shape.coveredX) * shape.coveredY * shape.depth;
    slot.pending = true;
    nextReadback = (nextReadback + 1) % readbacks.size();
}

// The descriptor's volume size (+0x30 width, +0x34 height, +0x38 slices) as the game's dispatches cover it.
bool ShapeOf(const void* descriptor, Shape& shape) noexcept {
    const auto* d = static_cast<const std::uint8_t*>(descriptor);
    const std::uint32_t width = *reinterpret_cast<const std::uint32_t*>(d + 0x30), height = *reinterpret_cast<const std::uint32_t*>(d + 0x34),
                        depth = *reinterpret_cast<const std::uint32_t*>(d + 0x38);
    shape = {(width >> 5) << 5, (height >> 5) << 5, depth, depth & 1u};
    return shape.coveredX && shape.coveredY && depth && shape.coveredX <= volumeDesc.width && shape.coveredY <= volumeDesc.height &&
           depth <= volumeDesc.depth;
}

// Production sum writes only the accumulation volume (the apply step's sole input; nothing reads the copy volume's SRV).
void SumVolumes(W::ID3D11DeviceContext* context, const Shape& shape, const Volumes& v) {
    const bool limited = columnLimits && (inPlaceNoCopyShader ? inPlaceLimitShader != nullptr : sumLimitShader != nullptr);
    if (inPlaceNoCopyShader) {
        SavedState saved(context);
        // neither volume stays bound for reading; the column limits (if any) at t1
        const std::array<W::ID3D11ShaderResourceView*, 4> srvs{nullptr, limited ? columnLimits : nullptr, nullptr, nullptr};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        const std::array<W::ID3D11UnorderedAccessView*, 2> uavs{v.accUav, nullptr};
        context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data(), nullptr);
        context->CSSetConstantBuffers(0, 1, &shapeBuffer);
        context->CSSetShader(limited ? inPlaceLimitShader : inPlaceNoCopyShader, nullptr, 0);
        context->Dispatch((shape.coveredX + 7) / 8, (shape.coveredY + 7) / 8, 1);
        return;
    }
    SavedState saved(context);
    if (limited) {  // the same sum, each column stopping at its slice count (the limits at t1)
        const std::array<W::ID3D11UnorderedAccessView*, 2> uavs{v.accUav, nullptr};
        context->CSSetUnorderedAccessViews(0, static_cast<std::uint32_t>(uavs.size()), uavs.data(), nullptr);
        const std::array<W::ID3D11ShaderResourceView*, 4> srvs{v.copySrv, columnLimits, nullptr, nullptr};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSSetConstantBuffers(0, 1, &shapeBuffer);
        context->CSSetShader(sumLimitShader, nullptr, 0);
        context->Dispatch((shape.coveredX + 7) / 8, (shape.coveredY + 7) / 8, 1);
    } else {
        RunSum(context, shape, v.copySrv, v.accUav);
    }
}

// Community Shaders and Open Shaders (both CommunityShaders.dll) already sum the volume in one dispatch: they cut the slice loop
// to one step (its first dispatch call and its loop jump made no-ops) and their generate shader fills only the accumulation
// volume, so ours stays out (its copy path reads the density from the copy volume, and theirs leaves nothing to sum). Checked by
// module and by the loop's first
// dispatch call (call [rax+0x10] at SE 100309+0xA4, AE 107023+0x406), once, at the first sum.
bool OthersSumTheVolumeImpl() {
    static const bool others = [] {
        const auto at = REL::Module::IsAE() ? REL::ID(107023).address() + 0x406
                      : REL::Module::IsVR() ? REL::Offset(0x131B590).address() + 0xA4
                                            : REL::Offset(0x12DC3A0).address() + 0xA4;
        const auto* code = reinterpret_cast<const std::uint8_t*>(at);
        const bool module = GetModuleHandleW(L"CommunityShaders.dll") != nullptr || GetModuleHandleW(L"OpenShaders.dll") != nullptr ||
                            GetModuleHandleW(L"BottledShaders.dll") != nullptr || GetModuleHandleW(L"CommunityShadersExtended.dll") != nullptr;
        const bool patched = code[0] != 0xFF || code[1] != 0x50 || code[2] != 0x10;
        if (module || patched)
            logger::info("Volumetric single-pass sum: off, another plugin already sums the volume in one dispatch ({})",
                         module ? "CommunityShaders.dll is loaded" : "the slice loop is patched");
        return module || patched;
    }();
    return others;
}

void Sum(void* descriptor, void* b) {
    if (fusedDone) {
        fusedDone = false;
        // VolumeReach already generated and summed the accumulation volume in one fused pass; keep the game's state cache matching.
        SetSampler(0, 0, 0);
        Flush();
        ClearUav(0);
        return;
    }
    const auto mode = GetSettings().volumetricSinglePassSum;
    auto* context = mode && !broken && !OthersSumTheVolumeImpl() ? Context() : nullptr;
    Volumes v;
    if (!context || !descriptor || !Fetch(v) || !Prepare(context, v, mode)) {
        static bool loggedMiss = false;
        if (!loggedMiss && mode && GetSettings().diagnostics) {
            loggedMiss = true;
            logger::info("Volumetric single-pass sum: fallback (ctx {}, desc {}, accUav {}, accSrv {}, copySrv {}, broken {})",
                         context != nullptr, descriptor != nullptr, v.accUav != nullptr, v.accSrv != nullptr, v.copySrv != nullptr, broken);
        }
        return originalSum(descriptor, b);
    }
    Shape shape{};
    if (!ShapeOf(descriptor, shape) || !SetShape(context, shape)) return originalSum(descriptor, b);
    if (mode == 2) {
        context->CopyResource(savedDensity, v.copy);  // both volumes hold the raw density until the sum
        originalSum(descriptor, b);
        Check(context, shape, v);
        return;
    }
    // The game's own start (sampler 0, then the flush that applies the generate step's unbinding), so the device and the game's
    // state cache agree before and after our dispatch.
    SetSampler(0, 0, 0);
    Flush();
    SumVolumes(context, shape, v);
    // The game's own end: UAV slot 0 still holds the accumulation volume on the device, and its clearing waits for the next flush.
    ClearUav(0);
}

// Anniversary Edition: fused Generate+Sum hook right after UploadDynamicBufferData (107023+0x2F8). All SRVs, samplers,
// and UAVs are already staged in the game's compute state cache; we flush them, upload the 0x180-byte constants into our
// own CB0 buffer, dispatch VolumeFusedCS, and let the game's own epilogue unbind t0..t3/u1 before SumInline skips the loop.
bool FusedInline(void* descriptor) {
    fusedDone = false;
    if (GetSettings().volumetricSinglePassSum != 1 || broken || !descriptor || !aeFlushPendingState || !aeGenConstants || OthersSumTheVolumeImpl())
        return false;
    auto* context = Context();
    Volumes v;
    if (!context || !Fetch(v) || !Prepare(context, v, 1) || !fusedShader || !fusedConstantsBuffer) return false;
    Shape shape{};
    if (!ShapeOf(descriptor, shape)) return false;
    aeFlushPendingState(true);
    W::D3D11_MAPPED_SUBRESOURCE mapped{};
    if (context->Map(fusedConstantsBuffer, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &mapped) < 0) return false;
    std::memcpy(mapped.data, aeGenConstants, 0x180);
    context->Unmap(fusedConstantsBuffer, 0);
    W::ID3D11Buffer* oldCb = nullptr;
    W::ID3D11ComputeShader* oldCs = nullptr;
    context->CSGetConstantBuffers(0, 1, &oldCb);
    context->CSGetShader(&oldCs, nullptr, nullptr);
    context->CSSetConstantBuffers(0, 1, &fusedConstantsBuffer);
    context->CSSetShader(fusedShader, nullptr, 0);
    context->Dispatch(shape.coveredX >> 3, shape.coveredY >> 3, 1);
    context->CSSetConstantBuffers(0, 1, &oldCb);
    Release(oldCb);
    context->CSSetShader(oldCs, nullptr, 0);
    Release(oldCs);
    fusedDone = true;
    return true;
}

// Anniversary Edition: the sum is inlined in VolumetricLightingDescriptor::Render (ID 107023). The stub runs after the game's
// own start (sampler 0 and the flush) and, when this returns true, continues at the game's own end (the UAV 0 clearing).
bool SumInline(void* descriptor) {
    if (fusedDone) {
        fusedDone = false;
        return true;
    }
    if (GetSettings().volumetricSinglePassSum != 1 || broken || !descriptor || OthersSumTheVolumeImpl()) return false;
    auto* context = Context();
    Volumes v;
    if (!context || !Fetch(v) || !Prepare(context, v, 1)) return false;
    Shape shape{};
    if (!ShapeOf(descriptor, shape) || !SetShape(context, shape)) return false;
    SumVolumes(context, shape, v);
    return true;
}

void SumThunk(void* descriptor, void* b) {
    if (!timed) return Sum(descriptor, b);
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    gpu::Begin(gpu::Span::VolumeSum);
    Sum(descriptor, b);
    gpu::End();
    QueryPerformanceCounter(&end);
    std::scoped_lock guard(checkLock);
    ++sumCalls;
    sumTicks += static_cast<std::uint64_t>(end.QuadPart - start.QuadPart);
}

// AE (1.6.640, 1.6.1170, 1.6.1179 GOG, and 1.7.104 all share the exact layout, verified in Combined): at 107023+0x394
// "mov edi, 1; cmp [rbx+0x38], edi; jbe end" starts the slice loop after the game's own start; the end (+0x4AF) clears
// UAV 0 and returns. A 5-byte jump there leads to a stub: rcx = descriptor (rbx), call SumInline; handled: jump to the
// end; otherwise redo "mov edi, 1" and continue into the loop.
bool InstallInline() {
    if (GetModuleHandleW(L"CommunityShaders.dll") != nullptr || GetModuleHandleW(L"OpenShaders.dll") != nullptr ||
        GetModuleHandleW(L"BottledShaders.dll") != nullptr || GetModuleHandleW(L"CommunityShadersExtended.dll") != nullptr) {
        logger::info("Volumetric single-pass sum: skipped inline patch because Community Shaders / Open Shaders is loaded");
        return false;
    }
    const auto render = REL::ID(107023).address();
    const auto at = render + 0x394, end = render + 0x4AF;
    const auto* code = reinterpret_cast<const std::uint8_t*>(at);
    constexpr std::array<std::uint8_t, 10> loopStart{0xBF, 0x01, 0x00, 0x00, 0x00, 0x39, 0x7B, 0x38, 0x0F, 0x86};
    std::int32_t rel = 0;
    std::memcpy(&rel, code + 10, sizeof(rel));
    const auto* endCode = reinterpret_cast<const std::uint8_t*>(end);
    if (std::memcmp(code, loopStart.data(), loopStart.size()) != 0 || at + 14 + rel != end || endCode[0] != 0x45 || endCode[1] != 0x33 ||
        endCode[2] != 0xC0) {
        logger::warn("Volumetric single-pass sum: the code at {} is not the expected game code; left alone", reinterpret_cast<const void*>(at));
        return false;
    }
    auto* stub = static_cast<std::uint8_t*>(SKSE::GetTrampoline().allocate(52));
    std::size_t n = 0;
    const auto put = [&](std::initializer_list<std::uint8_t> bytes) { for (auto x : bytes) stub[n++] = x; };
    const auto put64 = [&](std::uint64_t value) { std::memcpy(stub + n, &value, 8); n += 8; };
    put({0x48, 0x8B, 0xCB});  // mov rcx, rbx
    put({0x48, 0xB8});        // mov rax, SumInline
    put64(reinterpret_cast<std::uint64_t>(&SumInline));
    put({0xFF, 0xD0});              // call rax
    put({0x84, 0xC0});              // test al, al
    put({0x74, 0x0E});              // jz +14 (the game's loop)
    put({0xFF, 0x25, 0, 0, 0, 0});  // jmp [rip]: the game's end
    put64(end);
    put({0xBF, 0x01, 0x00, 0x00, 0x00});  // mov edi, 1
    put({0xFF, 0x25, 0, 0, 0, 0});        // jmp [rip]: the loop's compare
    put64(at + 5);
    FlushInstructionCache(GetCurrentProcess(), stub, n);
    SKSE::GetTrampoline().write_branch<5>(at, reinterpret_cast<std::uintptr_t>(stub));
    FlushInstructionCache(GetCurrentProcess(), code, 5);

    // Also install the fused Generate+Sum hook at 107023+0x2F8 (verified identical on AE 1.6.640, 1.6.1170, 1.6.1179 GOG,
    // and 1.7.104): lea rdx,[rip+disp32] at +0x2E5 gives g_VolumetricLightingGenerateConstants; call rel32 at +0x38F gives
    // FlushPendingState; +0x2F8 is "mov rcx,[rbx+0x50]; xor edx,edx" (6 bytes), and +0x31C is the Generate epilogue.
    bool fusedInstalled = false;
    const auto genAt = render + 0x2F8, genAfter = render + 0x31C;
    const auto* leaCode = reinterpret_cast<const std::uint8_t*>(render + 0x2E5);
    const auto* genCode = reinterpret_cast<const std::uint8_t*>(genAt);
    const auto* callDisp = reinterpret_cast<const std::uint8_t*>(render + 0x318);
    const auto* flushCall = reinterpret_cast<const std::uint8_t*>(render + 0x38F);
    const auto* epilogueCode = reinterpret_cast<const std::uint8_t*>(genAfter);
    constexpr std::array<std::uint8_t, 4> genHead{0x48, 0x8B, 0x4B, 0x50};
    constexpr std::array<std::uint8_t, 4> genCall{0x41, 0xFF, 0x52, 0x10};
    if (leaCode[0] == 0x48 && leaCode[1] == 0x8D && leaCode[2] == 0x15 &&
        std::memcmp(genCode, genHead.data(), genHead.size()) == 0 &&
        (genCode[4] == 0x33 || genCode[4] == 0x31) && genCode[5] == 0xD2 &&
        std::memcmp(callDisp, genCall.data(), genCall.size()) == 0 &&
        flushCall[0] == 0xE8 && epilogueCode[0] == 0x45 && epilogueCode[1] == 0x33 && epilogueCode[2] == 0xC0) {
        std::int32_t constDisp = 0, flushDisp = 0;
        std::memcpy(&constDisp, leaCode + 3, sizeof(constDisp));
        std::memcpy(&flushDisp, flushCall + 1, sizeof(flushDisp));
        aeGenConstants = reinterpret_cast<const void*>(render + 0x2E5 + 7 + constDisp);
        aeFlushPendingState = reinterpret_cast<FlushFn>(render + 0x38F + 5 + flushDisp);
        auto* fstub = static_cast<std::uint8_t*>(SKSE::GetTrampoline().allocate(64));
        std::size_t fn = 0;
        const auto fput = [&](std::initializer_list<std::uint8_t> bytes) { for (auto x : bytes) fstub[fn++] = x; };
        const auto fput64 = [&](std::uint64_t value) { std::memcpy(fstub + fn, &value, 8); fn += 8; };
        fput({0x48, 0x8B, 0xCB});  // mov rcx, rbx
        fput({0x48, 0xB8});        // mov rax, FusedInline
        fput64(reinterpret_cast<std::uint64_t>(&FusedInline));
        fput({0xFF, 0xD0});              // call rax
        fput({0x84, 0xC0});              // test al, al
        fput({0x74, 0x0E});              // jz +14 (the game's generate)
        fput({0xFF, 0x25, 0, 0, 0, 0});  // jmp [rip]: Generate epilogue (+0x31C)
        fput64(genAfter);
        fput({0x48, 0x8B, 0x4B, 0x50, genCode[4], genCode[5]});  // mov rcx, [rbx+0x50]; xor edx, edx
        fput({0xFF, 0x25, 0, 0, 0, 0});              // jmp [rip]: +0x2FE
        fput64(genAt + 6);
        FlushInstructionCache(GetCurrentProcess(), fstub, fn);
        SKSE::GetTrampoline().write_branch<5>(genAt, reinterpret_cast<std::uintptr_t>(fstub));
        FlushInstructionCache(GetCurrentProcess(), genCode, 5);
        fusedInstalled = true;
    }
    logger::info("Volumetric single-pass sum installed (inline loop at {}, fused generate+sum {})",
                 reinterpret_cast<const void*>(at), fusedInstalled ? "installed" : "not installed");
    return true;
}
}  // namespace

void SetLimits(W::ID3D11ShaderResourceView* limits) noexcept { columnLimits = limits; }
void SetFusedDone(bool done) noexcept { fusedDone = done; }
bool InPlace() noexcept { return inPlaceNoCopyShader != nullptr; }
bool Installed() noexcept { return hooked; }
bool OthersSumTheVolume() { return OthersSumTheVolumeImpl(); }

bool Install(bool wantTimed) {
    timed = timed || wantTimed;
    if (hooked) return true;
    const auto& s = GetSettings();
    const bool wantToggle = menu::Available() || (s.developmentControls && (s.labTogglePart == "volumesum" || s.labTogglePart == "all"));
    if (!wantTimed && s.volumetricSinglePassSum == 0 && !wantToggle) return false;
    if (REL::Module::IsAE()) {
        if (wantTimed) return false;  // the census times SE only
        if (s.volumetricSinglePassSum == 2) logger::info("Volumetric single-pass sum: the check runs on SE 1.5.97 only; the game's sum runs");
        hooked = (s.volumetricSinglePassSum == 1 || wantToggle) && InstallInline();
        return hooked;
    }
    const auto version = REL::Module::get().version();
    if (REL::Module::IsVR()) {
        if (version != REL::Version(1, 4, 15, 0)) {
            if (s.volumetricSinglePassSum) logger::info("Volumetric single-pass sum: not available on this VR version");
            return false;
        }
        originalSum = reinterpret_cast<SumFn>(patch::HookCall("Volumetric lighting sum", REL::Offset(0x131B35F).address(),
                                                              REL::Offset(0x131B590).address(), reinterpret_cast<const void*>(&SumThunk)));
        hooked = originalSum != nullptr;
        if (hooked) logger::info("Volumetric lighting sum hooked on VR (SinglePassSum {})", s.volumetricSinglePassSum);
        return hooked;
    }
    if (version != REL::Version(1, 5, 97, 0)) {
        if (s.volumetricSinglePassSum) logger::info("Volumetric single-pass sum: not available on this game version");
        return false;
    }
    originalSum = reinterpret_cast<SumFn>(patch::HookCall("Volumetric lighting sum", REL::Offset(0x12DC16F).address(), REL::Offset(0x12DC3A0).address(),
                                                          reinterpret_cast<const void*>(&SumThunk)));
    hooked = originalSum != nullptr;
    if (hooked) logger::info("Volumetric lighting sum hooked (SinglePassSum {})", s.volumetricSinglePassSum);
    return hooked;
}

void Report() {
    if (timed) {
        std::uint64_t calls, ticks;
        {
            std::scoped_lock guard(checkLock);
            calls = sumCalls, ticks = sumTicks;
            sumCalls = sumTicks = 0;
        }
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        const double ms = calls ? 1000.0 * static_cast<double>(ticks) / static_cast<double>(frequency.QuadPart) / static_cast<double>(calls) : 0.0;
        logger::info("Volumetric sum: {} calls, CPU {:.3f} ms per call (SinglePassSum {})", calls, ms, GetSettings().volumetricSinglePassSum);
    }
    if (GetSettings().volumetricSinglePassSum != 2) return;
    std::uint64_t frames, cells, acc, copy, skipped;
    {
        std::scoped_lock guard(checkLock);
        frames = checkFrames, cells = checkCells, acc = accDiffer, copy = copyDiffer, skipped = checkSkipped;
        checkFrames = checkCells = accDiffer = copyDiffer = checkSkipped = 0;
    }
    logger::info("Volumetric sum check: {} frames, {} cells compared, accumulation differs in {}, copy differs in {}, {} frames unchecked", frames,
                 cells, acc, copy, skipped);
}
}  // namespace fl::volume
