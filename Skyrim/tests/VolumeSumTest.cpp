// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Graphics-card check (no game): the single-pass volume sum against the game's own per-slice sum. The game's slice step shader
// is read from a file given on the command line (extracted from the game's shader archive, not shipped). Both run on random
// volumes through the game's exact ping-pong loop, on WARP by default (--hardware for the graphics card), for R32F and R16F
// volumes, even and odd slice counts, and widths that are not multiples of 32; every cell must match bit for bit.
#include <Windows.h>
#include <d3d11.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "g_VolumeSumCS.h"
#include "g_VolumeSumHalfCS.h"
#include "g_VolumeSumHalfInPlaceCS.h"
#include "g_VolumeSumHalfInPlaceNoCopyCS.h"
#include "g_VolumeSumHalfInPlaceLimitCS.h"
#include "g_VolumeSumInPlaceCS.h"
#include "g_VolumeSumInPlaceNoCopyCS.h"
#include "g_VolumeSumInPlaceLimitCS.h"

namespace {
template <class T>
struct Ptr {
    T* p{};
    ~Ptr() {
        if (p) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};

ID3D11Device* device = nullptr;
ID3D11DeviceContext* context = nullptr;
std::vector<char> gameStep;
int failures = 0;

struct Volume {
    Ptr<ID3D11Texture3D> texture;
    Ptr<ID3D11ShaderResourceView> srv;
    Ptr<ID3D11UnorderedAccessView> uav;
};

bool Make(Volume& v, UINT w, UINT h, UINT d, DXGI_FORMAT format, const void* data, UINT pixelBytes) {
    D3D11_TEXTURE3D_DESC desc{w, h, d, 1, format, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_SUBRESOURCE_DATA init{data, w * pixelBytes, w * h * pixelBytes};
    return device->CreateTexture3D(&desc, &init, &v.texture) >= 0 && device->CreateShaderResourceView(v.texture, nullptr, &v.srv) >= 0 &&
           device->CreateUnorderedAccessView(v.texture, nullptr, &v.uav) >= 0;
}

std::vector<std::uint16_t> Read(ID3D11Texture3D* texture, UINT w, UINT h, UINT d, UINT pixelBytes) {
    D3D11_TEXTURE3D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Ptr<ID3D11Texture3D> staging;
    std::vector<std::uint16_t> out(static_cast<size_t>(w) * h * d * pixelBytes / 2);
    if (device->CreateTexture3D(&desc, nullptr, &staging) < 0) return out;
    context->CopyResource(staging, texture);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (context->Map(staging, 0, D3D11_MAP_READ, 0, &m) < 0) return out;
    for (UINT z = 0; z < d; ++z)
        for (UINT y = 0; y < h; ++y)
            std::memcpy(reinterpret_cast<char*>(out.data()) + (static_cast<size_t>(z) * h + y) * w * pixelBytes,
                        static_cast<const char*>(m.pData) + z * m.DepthPitch + y * m.RowPitch, w * pixelBytes);
    context->Unmap(staging, 0);
    return out;
}

ID3D11Buffer* Constants(const void* data, UINT bytes) {
    D3D11_BUFFER_DESC desc{(bytes + 15) / 16 * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    std::array<char, 64> padded{};
    std::memcpy(padded.data(), data, bytes);
    D3D11_SUBRESOURCE_DATA init{padded.data(), 0, 0};
    ID3D11Buffer* buffer = nullptr;
    device->CreateBuffer(&desc, &init, &buffer);
    return buffer;
}

void Unbind() {
    ID3D11UnorderedAccessView* noUav[2]{};
    ID3D11ShaderResourceView* noSrv[2]{};
    context->CSSetUnorderedAccessViews(0, 2, noUav, nullptr);
    context->CSSetShaderResources(0, 2, noSrv);
}

// The single-pass shader for a format: reading a shader resource (then copied), or in place writing both volumes.
void MakeSum(bool half, bool inPlace, ID3D11ComputeShader** shader) {
    const auto make = [&](const BYTE* code, size_t size) { device->CreateComputeShader(code, size, nullptr, shader); };
    if (inPlace) half ? make(g_VolumeSumHalfInPlaceCS, sizeof(g_VolumeSumHalfInPlaceCS)) : make(g_VolumeSumInPlaceCS, sizeof(g_VolumeSumInPlaceCS));
    else half ? make(g_VolumeSumHalfCS, sizeof(g_VolumeSumHalfCS)) : make(g_VolumeSumCS, sizeof(g_VolumeSumCS));
}

// In place needs typed loads of the volume's format from an unordered-access view (R32F always; R16F is optional).
bool TypedLoads(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_R32_FLOAT) return true;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{format, 0};
    return device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support)) >= 0 &&
           (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
}

// Random non-negative densities, as the generate step writes them (shadowed cells are zero); `halves` holds them rounded to
// float16 for an R16F volume.
struct Densities {
    std::vector<float> density;
    std::vector<std::uint16_t> halves;
    const void* data{};
};

Densities Random(UINT w, UINT h, UINT d, bool half, unsigned seed) {
    Densities out;
    auto& density = out.density;
    auto& halves = out.halves;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> value(0.0f, 1.0f);
    density.resize(static_cast<size_t>(w) * h * d);
    for (auto& x : density) x = (rng() % 5 == 0) ? 0.0f : value(rng) * value(rng);
    out.data = density.data();
    if (half) {
        halves.resize(density.size());
        for (size_t i = 0; i < density.size(); ++i) {
            // round to nearest even into float16 on the CPU: the texture then holds exact halves
            float f = density[i];
            std::uint32_t bits;
            std::memcpy(&bits, &f, 4);
            const std::uint32_t sign = (bits >> 16) & 0x8000;
            int exp = static_cast<int>((bits >> 23) & 0xFF) - 127 + 15;
            std::uint32_t mant = bits & 0x7FFFFF;
            std::uint16_t h16 = 0;
            if (exp <= 0) {
                if (exp >= -10) {
                    mant |= 0x800000;
                    const int shift = 14 - exp;
                    std::uint32_t m = mant >> shift;
                    const std::uint32_t rest = mant & ((1u << shift) - 1), halfway = 1u << (shift - 1);
                    if (rest > halfway || (rest == halfway && (m & 1))) ++m;
                    h16 = static_cast<std::uint16_t>(sign | m);
                } else {
                    h16 = static_cast<std::uint16_t>(sign);
                }
            } else {
                std::uint32_t m = mant >> 13;
                const std::uint32_t rest = mant & 0x1FFF;
                std::uint32_t e = static_cast<std::uint32_t>(exp);
                if (rest > 0x1000 || (rest == 0x1000 && (m & 1))) {
                    if (++m == 0x400) m = 0, ++e;
                }
                h16 = static_cast<std::uint16_t>(sign | (e << 10) | m);
            }
            halves[i] = h16;
        }
        out.data = halves.data();
    }
    return out;
}

void Case(UINT w, UINT h, UINT d, bool half, D3D11_FILTER filter, unsigned seed, bool inPlace) {
    const UINT pixelBytes = half ? 2 : 4;
    const DXGI_FORMAT format = half ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R32_FLOAT;
    const Densities random = Random(w, h, d, half, seed);
    const auto& density = random.density;
    const void* data = random.data;
    Volume a, b, raw, ours;
    if (!Make(a, w, h, d, format, data, pixelBytes) || !Make(b, w, h, d, format, data, pixelBytes) || !Make(raw, w, h, d, format, data, pixelBytes) ||
        !Make(ours, w, h, d, format, data, pixelBytes)) {
        std::printf("FAIL: could not make volumes\n");
        ++failures;
        return;
    }
    // The game's sum: steps 1, 2, ... in pairs (odd steps write the copy volume b from a, even steps write a from b), each one
    // dispatch of (w >> 5, h >> 5, 1) groups with StepIndex in cb0[1].x and the dimensions in cb0[0].
    Ptr<ID3D11ComputeShader> step;
    if (device->CreateComputeShader(gameStep.data(), gameStep.size(), nullptr, &step) < 0) {
        std::printf("FAIL: the game's step shader did not load\n");
        ++failures;
        return;
    }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = filter;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    Ptr<ID3D11SamplerState> sampler;
    device->CreateSamplerState(&sd, &sampler);
    context->CSSetShader(step, nullptr, 0);
    ID3D11SamplerState* s0 = sampler;
    context->CSSetSamplers(0, 1, &s0);
    for (UINT s = 1; s < d; s += 2) {
        for (UINT k = 0; k < 2; ++k) {
            const UINT index = s + k;
            struct {
                float dims[4];
                int stepIndex[4];
            } cb{{static_cast<float>(w), static_cast<float>(h), static_cast<float>(d), 0.0f}, {static_cast<int>(index), 0, 0, 0}};
            Ptr<ID3D11Buffer> buffer;
            buffer.p = Constants(&cb, sizeof(cb));
            ID3D11Buffer* cbs[1]{buffer};
            context->CSSetConstantBuffers(0, 1, cbs);
            Unbind();
            ID3D11UnorderedAccessView* uav = k == 0 ? b.uav : a.uav;
            ID3D11ShaderResourceView* srv = k == 0 ? a.srv : b.srv;
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShaderResources(0, 1, &srv);
            context->Dispatch(w >> 5, h >> 5, 1);
        }
    }
    Unbind();
    // Ours: the same shader (and copy) the plugin uses. In place, both volumes start with the density, as after the generate step.
    const UINT coveredX = (w >> 5) << 5, coveredY = (h >> 5) << 5, odd = d & 1;
    Ptr<ID3D11ComputeShader> sum;
    MakeSum(half, inPlace, &sum);
    const UINT shape[4]{coveredX, coveredY, d, odd};
    Ptr<ID3D11Buffer> shapeBuffer;
    shapeBuffer.p = Constants(shape, sizeof(shape));
    ID3D11Buffer* cbs[1]{shapeBuffer};
    context->CSSetConstantBuffers(0, 1, cbs);
    context->CSSetShader(sum, nullptr, 0);
    if (inPlace) {
        ID3D11UnorderedAccessView* uavs[2]{ours.uav, raw.uav};
        context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        context->Dispatch((coveredX + 7) / 8, (coveredY + 7) / 8, 1);
        Unbind();
    } else {
        ID3D11UnorderedAccessView* uav = ours.uav;
        ID3D11ShaderResourceView* srv = raw.srv;
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetShaderResources(0, 1, &srv);
        context->Dispatch((coveredX + 7) / 8, (coveredY + 7) / 8, 1);
        Unbind();
        // The copy volume: the raw density, then our sums in every covered slice but the last when the count is odd.
        const D3D11_BOX box{0, 0, 0, coveredX, coveredY, d - odd};
        if (box.back > box.front) context->CopySubresourceRegion(raw.texture, 0, 0, 0, 0, ours.texture, 0, &box);
    }
    const auto gameAcc = Read(a.texture, w, h, d, pixelBytes), gameCopy = Read(b.texture, w, h, d, pixelBytes);
    const auto ourAcc = Read(ours.texture, w, h, d, pixelBytes), ourCopy = Read(raw.texture, w, h, d, pixelBytes);
    size_t accDiffer = 0, copyDiffer = 0;
    const size_t words = pixelBytes / 2;
    for (UINT z = 0; z < d; ++z)
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const size_t i = ((static_cast<size_t>(z) * h + y) * w + x) * words;
                accDiffer += std::memcmp(&gameAcc[i], &ourAcc[i], pixelBytes) != 0;
                copyDiffer += std::memcmp(&gameCopy[i], &ourCopy[i], pixelBytes) != 0;
            }
    // Guards: the read-back must hold real sums (not zeros from a failed copy), and for R32F the game's sums must equal a CPU sum
    // made with the same additions in the same order.
    size_t nonzero = 0, cpuDiffer = 0;
    for (size_t i = 0; i < gameAcc.size(); i += words) nonzero += (gameAcc[i] | (words > 1 ? gameAcc[i + 1] : 0)) != 0;
    if (!half)
        for (UINT y = 0; y < coveredY; ++y)
            for (UINT x = 0; x < coveredX; ++x) {
                float sumCpu = 0.0f;
                for (UINT z = 0; z < d; ++z) {
                    const size_t cell = (static_cast<size_t>(z) * h + y) * w + x;
                    sumCpu = z == 0 ? density[cell] : sumCpu + density[cell];
                    cpuDiffer += std::memcmp(&gameAcc[cell * words], &sumCpu, 4) != 0;
                }
            }
    const bool ok = accDiffer == 0 && copyDiffer == 0 && nonzero > gameAcc.size() / words / 4 && cpuDiffer == 0;
    if (!ok) std::printf("      nonzero cells %zu of %zu, game vs CPU sums differ in %zu\n", nonzero, gameAcc.size() / words, cpuDiffer);
    std::printf("%s: %ux%ux%u %s, filter %s, %s: accumulation differs in %zu cells, copy in %zu\n", ok ? "ok  " : "FAIL", w, h, d, half ? "R16F" : "R32F",
                filter == D3D11_FILTER_MIN_MAG_MIP_POINT ? "point" : "linear", inPlace ? "in place" : "with copy", accDiffer, copyDiffer);
    if (!ok) ++failures;
}

// --bench (graphics card): GPU and CPU time per frame of the game's per-slice sum (a dynamic constant buffer written, views
// rebound and one dispatch per step, as the game does) against the single pass and its copy. The game's own state-cache
// work per step is not included, so the game's CPU cost is higher than shown.
void Bench(UINT w, UINT h, UINT d, bool half) {
    const UINT pixelBytes = half ? 2 : 4;
    const DXGI_FORMAT format = half ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R32_FLOAT;
    // Random densities, not zeros: the graphics card compresses uniform data, which would flatter both sums.
    const Densities random = Random(w, h, d, half, 7);
    const void* data = random.data;
    Volume a, b, raw, ours;
    if (!Make(a, w, h, d, format, data, pixelBytes) || !Make(b, w, h, d, format, data, pixelBytes) || !Make(raw, w, h, d, format, data, pixelBytes) ||
        !Make(ours, w, h, d, format, data, pixelBytes))
        return;
    Ptr<ID3D11ComputeShader> step, sum, sumInPlace, sumInPlaceNoCopy;
    device->CreateComputeShader(gameStep.data(), gameStep.size(), nullptr, &step);
    MakeSum(half, false, &sum);
    MakeSum(half, true, &sumInPlace);
    if (half) device->CreateComputeShader(g_VolumeSumHalfInPlaceNoCopyCS, sizeof(g_VolumeSumHalfInPlaceNoCopyCS), nullptr, &sumInPlaceNoCopy);
    else device->CreateComputeShader(g_VolumeSumInPlaceNoCopyCS, sizeof(g_VolumeSumInPlaceNoCopyCS), nullptr, &sumInPlaceNoCopy);
    D3D11_BUFFER_DESC cbDesc{32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    Ptr<ID3D11Buffer> stepBuffer, shapeBuffer;
    device->CreateBuffer(&cbDesc, nullptr, &stepBuffer);
    device->CreateBuffer(&cbDesc, nullptr, &shapeBuffer);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    Ptr<ID3D11SamplerState> sampler;
    device->CreateSamplerState(&sd, &sampler);
    const auto write = [](ID3D11Buffer* buffer, const void* data, size_t bytes) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &m) >= 0) {
            std::memcpy(m.pData, data, bytes);
            context->Unmap(buffer, 0);
        }
    };
    const auto game = [&] {
        context->CSSetShader(step, nullptr, 0);
        ID3D11SamplerState* s0 = sampler;
        context->CSSetSamplers(0, 1, &s0);
        ID3D11Buffer* cbs[1]{stepBuffer};
        context->CSSetConstantBuffers(0, 1, cbs);
        for (UINT s = 1; s < d; s += 2)
            for (UINT k = 0; k < 2; ++k) {
                struct {
                    float dims[4];
                    int stepIndex[4];
                } cb{{static_cast<float>(w), static_cast<float>(h), static_cast<float>(d), 0.0f}, {static_cast<int>(s + k), 0, 0, 0}};
                write(stepBuffer, &cb, sizeof(cb));
                Unbind();
                ID3D11UnorderedAccessView* uav = k == 0 ? b.uav : a.uav;
                ID3D11ShaderResourceView* srv = k == 0 ? a.srv : b.srv;
                context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
                context->CSSetShaderResources(0, 1, &srv);
                context->Dispatch(w >> 5, h >> 5, 1);
            }
        Unbind();
    };
    const UINT coveredX = (w >> 5) << 5, coveredY = (h >> 5) << 5, odd = d & 1;
    const auto single = [&](bool inPlace, bool copy) {
        const UINT shape[4]{coveredX, coveredY, d, odd};
        write(shapeBuffer, shape, sizeof(shape));
        ID3D11Buffer* cbs[1]{shapeBuffer};
        context->CSSetConstantBuffers(0, 1, cbs);
        context->CSSetShader(inPlace ? sumInPlace : sum, nullptr, 0);
        if (inPlace) {
            ID3D11UnorderedAccessView* uavs[2]{ours.uav, raw.uav};
            context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            context->Dispatch((coveredX + 7) / 8, (coveredY + 7) / 8, 1);
            Unbind();
            return;
        }
        ID3D11UnorderedAccessView* uav = ours.uav;
        ID3D11ShaderResourceView* srv = raw.srv;
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetShaderResources(0, 1, &srv);
        context->Dispatch((coveredX + 7) / 8, (coveredY + 7) / 8, 1);
        Unbind();
        const D3D11_BOX box{0, 0, 0, coveredX, coveredY, d - odd};
        if (copy && box.back > box.front) context->CopySubresourceRegion(raw.texture, 0, 0, 0, 0, ours.texture, 0, &box);
    };
    const auto singleNoCopy = [&] {
        const UINT shape[4]{coveredX, coveredY, d, odd};
        write(shapeBuffer, shape, sizeof(shape));
        ID3D11Buffer* cbs[1]{shapeBuffer};
        context->CSSetConstantBuffers(0, 1, cbs);
        context->CSSetShader(sumInPlaceNoCopy, nullptr, 0);
        ID3D11UnorderedAccessView* uav = ours.uav;
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->Dispatch((coveredX + 7) / 8, (coveredY + 7) / 8, 1);
        Unbind();
    };
    const auto time = [&](auto&& work, const char* name) {
        constexpr int frames = 200;
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        Ptr<ID3D11Query> disjoint, begin, end;
        device->CreateQuery(&qd, &disjoint);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        device->CreateQuery(&qd, &begin);
        device->CreateQuery(&qd, &end);
        work();  // warm-up
        context->Flush();
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        context->Begin(disjoint);
        context->End(begin);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < frames; ++i) work();
        QueryPerformanceCounter(&t1);
        context->End(end);
        context->End(disjoint);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
        while (context->GetData(disjoint, &clock, sizeof(clock), 0) != S_OK) Sleep(1);
        UINT64 from = 0, to = 0;
        while (context->GetData(begin, &from, sizeof(from), 0) != S_OK) Sleep(1);
        while (context->GetData(end, &to, sizeof(to), 0) != S_OK) Sleep(1);
        const double gpuMs = clock.Disjoint ? -1.0 : 1000.0 * static_cast<double>(to - from) / static_cast<double>(clock.Frequency) / frames;
        const double cpuMs = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart) / frames;
        std::printf("  %-15s GPU %.4f ms, CPU (D3D calls only) %.4f ms per frame\n", name, gpuMs, cpuMs);
    };
    std::printf("bench %ux%ux%u %s:\n", w, h, d, half ? "R16F" : "R32F");
    time(game, "game's sum");
    time([&] { single(false, true); }, "with copy");
    if (TypedLoads(format)) {
        time([&] { single(true, false); }, "in place (2vol)");
        time(singleNoCopy, "in place (1vol)");
    } else {
        std::printf("  in place: no typed loads of this format on this graphics card\n");
    }
    time([&] { single(false, false); }, "one volume only");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: VolumeSumTest <game slice-step shader .cso> [--hardware] [--bench]\n");
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    gameStep.assign(std::istreambuf_iterator<char>(file), {});
    bool hardware = false, bench = false;
    for (int i = 2; i < argc; ++i) {
        hardware = hardware || std::string(argv[i]) == "--hardware" || std::string(argv[i]) == "--bench";
        bench = bench || std::string(argv[i]) == "--bench";
    }
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (D3D11CreateDevice(nullptr, hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                          nullptr, &context) < 0) {
        std::printf("no device\n");
        return 2;
    }
    if (bench) {
        for (const bool half : {false, true}) {
            Bench(224, 128, 70, half);   // the game's default quality (1440p)
            Bench(320, 192, 90, half);   // the game's high quality (1440p)
            Bench(256, 144, 128, half);
        }
        context->Release();
        device->Release();
        return 0;
    }
    unsigned seed = 1;
    for (const bool half : {false, true})
        for (const auto filter : {D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_FILTER_MIN_MAG_MIP_LINEAR}) {
            for (const bool inPlace : {false, true}) {
                if (inPlace && !TypedLoads(half ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R32_FLOAT)) {
                    std::printf("skip: in place, no typed loads of %s\n", half ? "R16F" : "R32F");
                    continue;
                }
                Case(160, 96, 64, half, filter, seed++, inPlace);   // whole groups, even slices
                Case(100, 70, 45, half, filter, seed++, inPlace);   // partial groups, odd slices
                Case(320, 192, 90, half, filter, seed++, inPlace);  // the game's high quality
                Case(64, 40, 1, half, filter, seed++, inPlace);     // one slice: no sum at all
            }
        }
    context->Release();
    device->Release();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
