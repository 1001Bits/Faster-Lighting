// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "FroxelCensus.h"

#include "Census.h"
#include "GpuTimer.h"
#include "Settings.h"
#include "VolumeReach.h"

#include <Windows.h>

#include <mutex>

#include "g_FroxelDeepestCS.h"
#include "g_FroxelTotalsCS.h"
#include "g_FroxelTotalsCheckCS.h"

namespace fl::froxel {
namespace {
namespace W = REX::W32;

constexpr std::uint64_t kEvery = 8;  // measure one frame in this many

template <class T>
void Release(T*& p) noexcept {
    if (p) p->Release();
    p = nullptr;
}

struct Shape {
    std::uint32_t pixelsX, pixelsY, columnsX, columnsY, slices, unused[3];
};

W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* deepestShader = nullptr;
W::ID3D11ComputeShader* totalsShader = nullptr;
W::ID3D11ComputeShader* checkShader = nullptr;  // the same, also counting columns read past what SkipUnseen built
W::ID3D11Buffer* shapeBuffer = nullptr;
W::ID3D11SamplerState* clamped = nullptr;
W::ID3D11Buffer* deepest = nullptr;  // one float per column
W::ID3D11UnorderedAccessView* deepestUav = nullptr;
W::ID3D11ShaderResourceView* deepestSrv = nullptr;
std::uint32_t preparedColumns = 0;
W::ID3D11Buffer* totals = nullptr;
W::ID3D11UnorderedAccessView* totalsUav = nullptr;
struct Readback {
    W::ID3D11Buffer* buffer{};
    std::uint32_t slices{};
    bool pending{}, checked{};
};
std::array<Readback, 4> readbacks{};
std::size_t nextReadback = 0;
bool broken = false, described = false, missingNoted = false;
std::uint64_t calls = 0;

std::mutex lock;
struct Sums {
    std::uint64_t frames{}, need{}, columns{}, cells{}, full{}, quarter{}, half{}, threeQuarters{}, skipped{}, missing{};
    std::uint64_t checkedFrames{}, checkedColumns{}, readPastBuilt{};  // [Volumetric] SkipUnseen 2
} sums;

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    return renderer ? renderer->GetRuntimeData().context : nullptr;
}

W::ID3D11UnorderedAccessView* RawUav(W::ID3D11Buffer* buffer, std::uint32_t words) {
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.format = static_cast<W::DXGI_FORMAT>(39);  // R32_TYPELESS
    desc.viewDimension = W::D3D11_UAV_DIMENSION_BUFFER;
    desc.buffer = {0, words, W::D3D11_BUFFER_UAV_FLAG_RAW};
    W::ID3D11UnorderedAccessView* view = nullptr;
    return device->CreateUnorderedAccessView(buffer, &desc, &view) >= 0 ? view : nullptr;
}

// The shaders, constants, sampler, totals and read-back ring once; the per-column buffer for each volume size.
bool Prepare(W::ID3D11DeviceContext* context, std::uint32_t columns) {
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    if (!deepestShader) {
        if (device->CreateComputeShader(g_FroxelDeepestCS, sizeof(g_FroxelDeepestCS), nullptr, &deepestShader) < 0 ||
            device->CreateComputeShader(g_FroxelTotalsCS, sizeof(g_FroxelTotalsCS), nullptr, &totalsShader) < 0 ||
            device->CreateComputeShader(g_FroxelTotalsCheckCS, sizeof(g_FroxelTotalsCheckCS), nullptr, &checkShader) < 0)
            return false;
        W::D3D11_BUFFER_DESC shapeDesc{sizeof(Shape), W::D3D11_USAGE_DYNAMIC, W::D3D11_BIND_CONSTANT_BUFFER, W::D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (device->CreateBuffer(&shapeDesc, nullptr, &shapeBuffer) < 0) return false;
        W::D3D11_SAMPLER_DESC samplerDesc{};
        samplerDesc.filter = W::D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.addressU = samplerDesc.addressV = samplerDesc.addressW = W::D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.maxAnisotropy = 1;
        samplerDesc.comparisonFunc = W::D3D11_COMPARISON_NEVER;
        samplerDesc.maxLOD = 3.402823466e+38f;
        if (device->CreateSamplerState(&samplerDesc, &clamped) < 0) return false;
        W::D3D11_BUFFER_DESC totalsDesc{32, W::D3D11_USAGE_DEFAULT, W::D3D11_BIND_UNORDERED_ACCESS, 0,
                                        W::D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        if (device->CreateBuffer(&totalsDesc, nullptr, &totals) < 0 || !(totalsUav = RawUav(totals, 8))) return false;
        W::D3D11_BUFFER_DESC stagingDesc{32, W::D3D11_USAGE_STAGING, 0, W::D3D11_CPU_ACCESS_READ, 0, 0};
        for (auto& r : readbacks)
            if (device->CreateBuffer(&stagingDesc, nullptr, &r.buffer) < 0) return false;
    }
    if (preparedColumns == columns) return true;
    Release(deepestUav);
    Release(deepestSrv);
    Release(deepest);
    preparedColumns = 0;
    W::D3D11_BUFFER_DESC desc{4 * columns, W::D3D11_USAGE_DEFAULT, W::D3D11_BIND_UNORDERED_ACCESS | W::D3D11_BIND_SHADER_RESOURCE, 0,
                              W::D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    if (device->CreateBuffer(&desc, nullptr, &deepest) < 0 || !(deepestUav = RawUav(deepest, columns))) return false;
    W::D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.format = static_cast<W::DXGI_FORMAT>(39);  // R32_TYPELESS
    srvDesc.viewDimension = W::D3D11_SRV_DIMENSION_BUFFEREX;
    srvDesc.bufferEx = {0, columns, W::D3D11_BUFFEREX_SRV_FLAG_RAW};
    if (device->CreateShaderResourceView(deepest, &srvDesc, &deepestSrv) < 0) return false;
    preparedColumns = columns;
    return true;
}

// The compute stage's bindings used here, put back afterwards so the game's state cache still matches the device.
struct SavedState {
    W::ID3D11ComputeShader* shader{};
    std::array<W::ID3D11ShaderResourceView*, 2> srvs{};
    W::ID3D11UnorderedAccessView* uav{};
    W::ID3D11Buffer* constants{};
    W::ID3D11SamplerState* sampler{};
    explicit SavedState(W::ID3D11DeviceContext* c) : context(c) {
        context->CSGetShader(&shader, nullptr, nullptr);
        context->CSGetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSGetUnorderedAccessViews(0, 1, &uav);
        context->CSGetConstantBuffers(0, 1, &constants);
        context->CSGetSamplers(0, 1, &sampler);
    }
    ~SavedState() {
        W::ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);  // so the saved views can bind
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(srvs.size()), srvs.data());
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetSamplers(0, 1, &sampler);
        context->CSSetShader(shader, nullptr, 0);
        Release(shader);
        for (auto*& s : srvs) Release(s);
        Release(uav);
        Release(constants);
        Release(sampler);
    }
    W::ID3D11DeviceContext* context;
};

void Harvest(W::ID3D11DeviceContext* context) {
    for (auto& r : readbacks) {
        if (!r.pending) continue;
        W::D3D11_MAPPED_SUBRESOURCE mapped{};
        if (context->Map(r.buffer, 0, W::D3D11_MAP_READ, 0x100000L /* DO_NOT_WAIT */, &mapped) < 0) continue;
        std::array<std::uint32_t, 8> t{};
        std::memcpy(t.data(), mapped.data, sizeof(t));
        context->Unmap(r.buffer, 0);
        r.pending = false;
        std::scoped_lock guard(lock);
        ++sums.frames;
        sums.need += t[0];
        sums.columns += t[1];
        sums.cells += static_cast<std::uint64_t>(t[1]) * r.slices;
        sums.full += t[2];
        sums.quarter += t[3];
        sums.half += t[4];
        sums.threeQuarters += t[5];
        if (r.checked) {
            ++sums.checkedFrames;
            sums.checkedColumns += t[1];
            sums.readPastBuilt += t[6];
        }
    }
}

struct Views {
    std::array<W::ID3D11ShaderResourceView*, 4> ps{};
    ~Views() {
        for (auto*& s : ps) Release(s);
    }
};

// A view's 2D or 3D size, or false.
bool SizeOf(W::ID3D11ShaderResourceView* view, std::uint32_t& x, std::uint32_t& y, std::uint32_t& z) {
    W::ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    if (!resource) return false;
    bool ok = false;
    W::ID3D11Texture2D* flat = nullptr;
    W::ID3D11Texture3D* volume = nullptr;
    if (resource->QueryInterface(W::IID_ID3D11Texture2D, reinterpret_cast<void**>(&flat)) >= 0 && flat) {
        W::D3D11_TEXTURE2D_DESC desc{};
        flat->GetDesc(&desc);
        x = desc.width, y = desc.height, z = 1;
        ok = true;
        flat->Release();
    } else if (resource->QueryInterface(W::IID_ID3D11Texture3D, reinterpret_cast<void**>(&volume)) >= 0 && volume) {
        W::D3D11_TEXTURE3D_DESC desc{};
        volume->GetDesc(&desc);
        x = desc.width, y = desc.height, z = desc.depth;
        ok = true;
        volume->Release();
    }
    resource->Release();
    return ok;
}
}  // namespace

void Measure() {
    if (broken || (calls++ % kEvery) != 0) return;
    auto* context = Context();
    if (!context) return;
    Harvest(context);
    auto& slot = readbacks[nextReadback];
    if (slot.buffer && slot.pending) {
        std::scoped_lock guard(lock);
        ++sums.skipped;
        return;
    }
    // The apply step's pixel-shader inputs, still bound: t0 the depth, t2 the summed volume, t3 the depth-to-slice table.
    Views views;
    context->PSGetShaderResources(0, static_cast<std::uint32_t>(views.ps.size()), views.ps.data());
    W::D3D11_SHADER_RESOURCE_VIEW_DESC depthDesc{}, volumeDesc{}, tableDesc{};
    if (views.ps[0]) views.ps[0]->GetDesc(&depthDesc);
    if (views.ps[2]) views.ps[2]->GetDesc(&volumeDesc);
    if (views.ps[3]) views.ps[3]->GetDesc(&tableDesc);
    std::uint32_t px = 0, py = 0, pz = 0, vx = 0, vy = 0, vz = 0;
    if (depthDesc.viewDimension != W::D3D_SRV_DIMENSION_TEXTURE2D || volumeDesc.viewDimension != W::D3D_SRV_DIMENSION_TEXTURE3D ||
        tableDesc.viewDimension != W::D3D_SRV_DIMENSION_TEXTURE1D || !SizeOf(views.ps[0], px, py, pz) || !SizeOf(views.ps[2], vx, vy, vz) ||
        !px || !py || !vx || !vy || !vz) {
        if (!missingNoted) {
            missingNoted = true;
            logger::info("Froxel census: the apply step's inputs are not bound after it (views {} {} {}, kinds {} {} {})",
                         views.ps[0] != nullptr, views.ps[2] != nullptr, views.ps[3] != nullptr, static_cast<int>(depthDesc.viewDimension),
                         static_cast<int>(volumeDesc.viewDimension), static_cast<int>(tableDesc.viewDimension));
        }
        std::scoped_lock guard(lock);
        ++sums.missing;
        return;
    }
    if (!Prepare(context, vx * vy)) {
        logger::info("Froxel census: could not make its resources; off");
        broken = true;
        return;
    }
    if (!described) {
        described = true;
        logger::info("Froxel census: depth {}x{} (format {}), volume {}x{}x{}, one frame in {}", px, py, static_cast<std::uint32_t>(depthDesc.format),
                     vx, vy, vz, kEvery);
    }
    std::uint32_t drawnW = px, drawnH = py;
    census::DrawnSize(drawnW, drawnH);
    const Shape shape{std::min(drawnW, px), std::min(drawnH, py), vx, vy, vz, {}};
    W::D3D11_MAPPED_SUBRESOURCE mapped{};
    if (context->Map(shapeBuffer, 0, W::D3D11_MAP_WRITE_DISCARD, 0, &mapped) < 0) return;
    std::memcpy(mapped.data, &shape, sizeof(shape));
    context->Unmap(shapeBuffer, 0);

    gpu::BeginSplit(gpu::Span::Census);
    {
        SavedState saved(context);
        context->CSSetUnorderedAccessViews(0, 1, &deepestUav, nullptr);
        const std::array<W::ID3D11ShaderResourceView*, 2> inputs{views.ps[0], views.ps[3]};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(inputs.size()), inputs.data());
        context->CSSetConstantBuffers(0, 1, &shapeBuffer);
        context->CSSetSamplers(0, 1, &clamped);
        context->CSSetShader(deepestShader, nullptr, 0);
        context->Dispatch((vx + 7) / 8, (vy + 7) / 8, 1);

        W::ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        // [Volumetric] SkipUnseen 2: also count columns that read more slices than were built this frame.
        auto* built = GetSettings().volumetricSkipUnseen == 2 && reach::LastSlices() == vz ? reach::Limits() : nullptr;
        const std::array<W::ID3D11ShaderResourceView*, 2> columns{deepestSrv, built};
        context->CSSetShaderResources(0, static_cast<std::uint32_t>(columns.size()), columns.data());
        const std::uint32_t zeros[4]{};
        context->ClearUnorderedAccessViewUint(totalsUav, zeros);
        context->CSSetUnorderedAccessViews(0, 1, &totalsUav, nullptr);
        context->CSSetShader(built ? checkShader : totalsShader, nullptr, 0);
        slot.checked = built != nullptr;
        context->Dispatch((vx * vy + 63) / 64, 1, 1);
        context->CopyResource(slot.buffer, totals);
    }
    gpu::EndSplit();
    slot.slices = vz;
    slot.pending = true;
    nextReadback = (nextReadback + 1) % readbacks.size();
}

void Report() {
    Sums s;
    {
        std::scoped_lock guard(lock);
        s = sums;
        sums = {};
    }
    if (!s.frames && !s.missing) return;
    const double cells = s.cells ? static_cast<double>(s.cells) : 1.0, columns = s.columns ? static_cast<double>(s.columns) : 1.0;
    if (s.checkedFrames)
        logger::info("Volumetric skip unseen check: {} frames, {} columns compared, read past the built slices {}", s.checkedFrames,
                     s.checkedColumns, s.readPastBuilt);
    logger::info("Census: froxels in front of the scene {:.1f}% of the volume; columns needing every slice {:.1f}%, at most 3/4 {:.1f}%, "
                 "1/2 {:.1f}%, 1/4 {:.1f}% ({} frames measured, {} skipped, {} without inputs)",
                 100.0 * s.need / cells, 100.0 * s.full / columns, 100.0 * s.threeQuarters / columns, 100.0 * s.half / columns,
                 100.0 * s.quarter / columns, s.frames, s.skipped, s.missing);
}
}  // namespace fl::froxel
