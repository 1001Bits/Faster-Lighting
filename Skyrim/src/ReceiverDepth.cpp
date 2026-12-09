// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "ReceiverDepth.h"

#include "g_ReceiverDepthCS.h"

#include <Windows.h>

namespace fl::receivers {
namespace {
namespace W = REX::W32;

constexpr auto stillDrawing = static_cast<W::HRESULT>(0x887A000Au);  // DXGI_ERROR_WAS_STILL_DRAWING
constexpr std::uint32_t ringSize = 3;

struct Params {
    std::uint32_t width{}, height{}, tileSize{};
    float farDepth{};
};
static_assert(sizeof(Params) == 16);

struct Slot {
    W::ID3D11Texture2D* staging{};
    bool pending{};
    Grid info;  // without the depths
};

std::mutex gpuLock;
W::ID3D11Device* device = nullptr;
W::ID3D11ComputeShader* shader = nullptr;
W::ID3D11Buffer* params = nullptr;
Params paramsSet{};
W::ID3D11Texture2D* tiles = nullptr;
W::ID3D11UnorderedAccessView* tilesView = nullptr;
std::uint32_t tilesColumns = 0, tilesRows = 0;
std::array<Slot, ringSize> ring{};
std::uint32_t next = 0;
std::uint64_t lastFrame = ~0ull;
bool deviceFailed = false;
bool warnedView = false, warnedBound = false;
Grid scratch;

std::mutex resultLock;
Grid published;
bool hasResult = false;

template <class T>
void Release(T*& object) noexcept {
    if (object) object->Release();
    object = nullptr;
}
void ReleaseTargets() noexcept {
    Release(tilesView);
    Release(tiles);
    for (auto& slot : ring) {
        Release(slot.staging);
        slot.pending = false;
    }
    tilesColumns = tilesRows = 0;
}
void ReleaseDevice() noexcept {
    ReleaseTargets();
    Release(shader);
    Release(params);
    paramsSet = {};
    Release(device);
    deviceFailed = false;
}

bool CreateShader() {
    if (deviceFailed) return false;
    if (shader) return true;
    W::D3D11_BUFFER_DESC desc{};
    desc.byteWidth = sizeof(Params);
    desc.usage = W::D3D11_USAGE_DEFAULT;
    desc.bindFlags = W::D3D11_BIND_CONSTANT_BUFFER;
    if (device->CreateComputeShader(g_ReceiverDepthCS, sizeof(g_ReceiverDepthCS), nullptr, &shader) < 0 ||
        device->CreateBuffer(&desc, nullptr, &params) < 0) {
        Release(shader);
        Release(params);
        deviceFailed = true;
        return false;
    }
    return true;
}

bool Prepare(std::uint32_t columns, std::uint32_t rows) {
    if (deviceFailed) return false;
    if (!shader && !CreateShader()) return false;
    if (tiles && columns == tilesColumns && rows == tilesRows) return true;
    ReleaseTargets();
    W::D3D11_TEXTURE2D_DESC desc{};
    desc.width = columns;
    desc.height = rows;
    desc.mipLevels = 1;
    desc.arraySize = 1;
    desc.format = W::DXGI_FORMAT_R32G32_FLOAT;
    desc.sampleDesc.count = 1;
    desc.usage = W::D3D11_USAGE_DEFAULT;
    desc.bindFlags = W::D3D11_BIND_UNORDERED_ACCESS;
    W::D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.format = desc.format;
    view.viewDimension = W::D3D11_UAV_DIMENSION_TEXTURE2D;
    bool ok = device->CreateTexture2D(&desc, nullptr, &tiles) >= 0 && device->CreateUnorderedAccessView(tiles, &view, &tilesView) >= 0;
    desc.usage = W::D3D11_USAGE_STAGING;
    desc.bindFlags = 0;
    desc.cpuAccessFlags = W::D3D11_CPU_ACCESS_READ;
    for (auto& slot : ring) ok = ok && device->CreateTexture2D(&desc, nullptr, &slot.staging) >= 0;
    if (!ok) {
        logger::warn("Receiver depth: could not create its {}x{} tile textures", columns, rows);
        ReleaseTargets();
        deviceFailed = true;
        return false;
    }
    tilesColumns = columns;
    tilesRows = rows;
    return true;
}

void Publish(const Grid& info, const W::D3D11_MAPPED_SUBRESOURCE& mapped) {
    auto minDepth = std::move(scratch.minDepth), maxDepth = std::move(scratch.maxDepth);
    scratch = info;
    const auto count = static_cast<std::size_t>(info.columns) * info.rows;
    minDepth.resize(count);
    maxDepth.resize(count);
    for (std::uint32_t r = 0; r < info.rows; ++r) {
        const auto* row = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(mapped.data) + static_cast<std::size_t>(r) * mapped.rowPitch);
        for (std::uint32_t c = 0; c < info.columns; ++c) {
            minDepth[static_cast<std::size_t>(r) * info.columns + c] = row[2 * c];
            maxDepth[static_cast<std::size_t>(r) * info.columns + c] = row[2 * c + 1];
        }
    }
    scratch.minDepth = std::move(minDepth);
    scratch.maxDepth = std::move(maxDepth);
    std::scoped_lock guard(resultLock);
    std::swap(published, scratch);
    hasResult = true;
}

// Harvest finished readbacks oldest-first, publishing only the newest completed slot to avoid redundant copies.
void Harvest(W::ID3D11DeviceContext* context) {
    Slot* latest = nullptr;
    W::D3D11_MAPPED_SUBRESOURCE latestMapped{};
    for (std::uint32_t k = 0; k < ringSize; ++k) {
        auto& slot = ring[(next + k) % ringSize];
        if (!slot.pending) continue;
        W::D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto result = context->Map(slot.staging, 0, W::D3D11_MAP_READ, W::D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (result == stillDrawing) break;
        slot.pending = false;
        if (result < 0) continue;
        if (latest) context->Unmap(latest->staging, 0);
        if (mapped.data) {
            latest = &slot;
            latestMapped = mapped;
        } else {
            context->Unmap(slot.staging, 0);
        }
    }
    if (latest) {
        Publish(latest->info, latestMapped);
        context->Unmap(latest->staging, 0);
    }
}

W::ID3D11Resource* Readable(W::ID3D11ShaderResourceView* depth, std::uint32_t width, std::uint32_t height) {
    W::D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    depth->GetDesc(&view);
    bool ok = view.viewDimension == W::D3D11_SRV_DIMENSION_TEXTURE2D;
    switch (view.format) {
    case W::DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case W::DXGI_FORMAT_R32_FLOAT:
    case W::DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case W::DXGI_FORMAT_R16_UNORM:
        break;
    default:
        ok = false;
    }
    W::ID3D11Resource* raw = nullptr;
    if (ok) depth->GetResource(&raw);
    W::ID3D11Resource* resource = nullptr;
    if (raw) {
        W::ID3D11Texture2D* tex = nullptr;
        if (raw->QueryInterface(W::IID_ID3D11Texture2D, reinterpret_cast<void**>(&tex)) >= 0 && tex) {
            W::D3D11_TEXTURE2D_DESC desc{};
            tex->GetDesc(&desc);
            tex->Release();
            const auto mip = view.texture2D.mostDetailedMip;
            if (std::max(desc.width >> mip, 1u) >= width && std::max(desc.height >> mip, 1u) >= height) resource = raw;
        }
        raw->Release();
    }
    if (!resource && !warnedView) {
        warnedView = true;
        logger::warn("Receiver depth: cannot read the depth view (format {}, dimension {}) as {}x{}", static_cast<int>(view.format),
                     static_cast<int>(view.viewDimension), width, height);
    }
    return resource;
}

bool BoundForWriting(W::ID3D11DeviceContext* context, W::ID3D11Resource* resource) {
    W::ID3D11DepthStencilView* target = nullptr;
    context->OMGetRenderTargets(0, nullptr, &target);
    if (!target) return false;
    W::ID3D11Resource* bound = nullptr;
    target->GetResource(&bound);
    W::D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
    target->GetDesc(&desc);
    target->Release();
    if (bound) bound->Release();
    const bool writing = bound == resource && !(desc.flags & W::D3D11_DSV_READ_ONLY_DEPTH);
    if (writing && !warnedBound) {
        warnedBound = true;
        logger::warn("Receiver depth: the depth buffer is bound for writing at the capture; skipped");
    }
    return writing;
}

void Run(W::ID3D11DeviceContext* context, W::ID3D11ComputeShader* program, W::ID3D11ShaderResourceView* input,
         W::ID3D11UnorderedAccessView* output, W::ID3D11Buffer* constants, std::uint32_t x, std::uint32_t y) {
    W::ID3D11ComputeShader* oldShader = nullptr;
    W::ID3D11ShaderResourceView* oldView = nullptr;
    W::ID3D11UnorderedAccessView* oldTarget = nullptr;
    W::ID3D11Buffer* oldParams = nullptr;
    context->CSGetShader(&oldShader, nullptr, nullptr);
    context->CSGetShaderResources(0, 1, &oldView);
    context->CSGetUnorderedAccessViews(0, 1, &oldTarget);
    context->CSGetConstantBuffers(0, 1, &oldParams);
    context->CSSetShader(program, nullptr, 0);
    context->CSSetShaderResources(0, 1, &input);
    context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
    context->CSSetConstantBuffers(0, 1, &constants);
    context->Dispatch(x, y, 1);
    const std::uint32_t keepCount = ~0u;
    context->CSSetShader(oldShader, nullptr, 0);
    context->CSSetShaderResources(0, 1, &oldView);
    context->CSSetUnorderedAccessViews(0, 1, &oldTarget, &keepCount);
    context->CSSetConstantBuffers(0, 1, &oldParams);
    Release(oldShader);
    Release(oldView);
    Release(oldTarget);
    Release(oldParams);
}
}  // namespace

void Capture(W::ID3D11DeviceContext* context, W::ID3D11ShaderResourceView* depth, std::uint32_t width, std::uint32_t height,
             const float viewProj[16], std::uint64_t frame, const double origin[3], bool reversed) {
    if (!context || !depth || !viewProj || width == 0 || height == 0) return;
    std::scoped_lock guard(gpuLock);
    if (frame == lastFrame) return;
    W::ID3D11Device* current = nullptr;
    context->GetDevice(&current);
    if (!current) return;
    if (current != device) {
        ReleaseDevice();
        device = current;
    } else {
        current->Release();
    }
    Harvest(context);

    Grid info;
    info.frame = frame;
    info.width = width;
    info.height = height;
    info.tileSize = TileSize(width, height);
    info.columns = (width + info.tileSize - 1) / info.tileSize;
    info.rows = (height + info.tileSize - 1) / info.tileSize;
    info.reversed = reversed;
    for (std::size_t i = 0; i < 16; ++i) info.viewProj[i] = viewProj[i];
    if (!Invert(info.viewProj, info.inverse)) return;
    if (origin) info.origin = {origin[0], origin[1], origin[2]};

    auto* resource = Readable(depth, width, height);
    if (!resource || BoundForWriting(context, resource) || !Prepare(info.columns, info.rows)) return;
    const Params set{width, height, info.tileSize, info.FarDepth()};
    if (std::memcmp(&set, &paramsSet, sizeof(Params)) != 0) {
        context->UpdateSubresource(params, 0, nullptr, &set, 0, 0);
        paramsSet = set;
    }
    Run(context, shader, depth, tilesView, params, info.columns, info.rows);
    auto& slot = ring[next];
    context->CopyResource(slot.staging, tiles);
    slot.info = std::move(info);
    slot.pending = true;
    next = (next + 1) % ringSize;
    lastFrame = frame;
}

bool Latest(Grid& out) {
    std::scoped_lock guard(resultLock);
    if (!hasResult) return false;
    out = published;
    return true;
}

void Shutdown() {
    {
        std::scoped_lock guard(gpuLock);
        ReleaseDevice();
        lastFrame = ~0ull;
        scratch = {};
    }
    std::scoped_lock guard(resultLock);
    published = {};
    hasResult = false;
}
}  // namespace fl::receivers
