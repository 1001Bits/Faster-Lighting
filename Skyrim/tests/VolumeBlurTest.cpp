// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Graphics-card check and benchmark (no game): fused 2D groupshared volumetric blur (VolumeBlurHVCS) against the game's
// own two-pass H/V blur shaders (cs_0400c956.cso + cs_0400cf5e.cso). Verifies exactness on WARP (or --hardware) and
// benchmarks GPU time (--bench) on real hardware.
#include <Windows.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "g_VolumeBlurHVCS.h"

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
std::vector<char> gameBlurH, gameBlurV;
int failures = 0;

struct Tex2D {
    Ptr<ID3D11Texture2D> texture;
    Ptr<ID3D11ShaderResourceView> srv;
    Ptr<ID3D11UnorderedAccessView> uav;
};

bool MakeTex(Tex2D& t, UINT w, UINT h, DXGI_FORMAT fmt, const void* initData, UINT pitch) {
    D3D11_TEXTURE2D_DESC desc{w, h, 1, 1, fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_SUBRESOURCE_DATA init{initData, pitch, 0};
    return device->CreateTexture2D(&desc, initData ? &init : nullptr, &t.texture) >= 0 &&
           device->CreateShaderResourceView(t.texture, nullptr, &t.srv) >= 0 &&
           device->CreateUnorderedAccessView(t.texture, nullptr, &t.uav) >= 0;
}

std::vector<float> ReadFloat(ID3D11Texture2D* tex, UINT w, UINT h) {
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Ptr<ID3D11Texture2D> stg;
    std::vector<float> out(static_cast<size_t>(w) * h);
    if (device->CreateTexture2D(&desc, nullptr, &stg) < 0) return out;
    context->CopyResource(stg, tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (context->Map(stg, 0, D3D11_MAP_READ, 0, &m) < 0) return out;
    for (UINT y = 0; y < h; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * w, static_cast<const char*>(m.pData) + y * m.RowPitch, w * sizeof(float));
    context->Unmap(stg, 0);
    return out;
}

void Unbind() {
    ID3D11UnorderedAccessView* noUav[1]{};
    ID3D11ShaderResourceView* noSrv[2]{};
    context->CSSetUnorderedAccessViews(0, 1, noUav, nullptr);
    context->CSSetShaderResources(0, 2, noSrv);
}

void Case(UINT w, UINT h, unsigned seed, bool bench) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> valDist(0.0f, 1.0f);
    std::vector<float> input(static_cast<size_t>(w) * h), depth(static_cast<size_t>(w) * h);
    // Generate smooth depth regions with sharp foreground edges so both branches (blur & edge-skip) are heavily exercised.
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            input[i] = valDist(rng);
            const bool edge = ((x / 64) + (y / 48)) % 3 == 0;
            depth[i] = edge ? 0.45f + 0.0001f * static_cast<float>(x % 17) : 0.92f + 0.0001f * static_cast<float>(y % 13);
        }
    }
    Tex2D inTex, depTex, gameTemp, gameOut, fusedOut, fusedTemp;
    if (!MakeTex(inTex, w, h, DXGI_FORMAT_R32_FLOAT, input.data(), w * 4) ||
        !MakeTex(depTex, w, h, DXGI_FORMAT_R32_FLOAT, depth.data(), w * 4) ||
        !MakeTex(gameTemp, w, h, DXGI_FORMAT_R32_FLOAT, nullptr, 0) ||
        !MakeTex(gameOut, w, h, DXGI_FORMAT_R32_FLOAT, nullptr, 0) ||
        !MakeTex(fusedOut, w, h, DXGI_FORMAT_R32_FLOAT, nullptr, 0) ||
        !MakeTex(fusedTemp, w, h, DXGI_FORMAT_R32_FLOAT, nullptr, 0)) {
        std::printf("FAIL: textures %ux%u\n", w, h);
        ++failures;
        return;
    }

    Ptr<ID3D11ComputeShader> csH, csV, csFused;
    if (device->CreateComputeShader(gameBlurH.data(), gameBlurH.size(), nullptr, &csH) < 0 ||
        device->CreateComputeShader(gameBlurV.data(), gameBlurV.size(), nullptr, &csV) < 0 ||
        device->CreateComputeShader(g_VolumeBlurHVCS, sizeof(g_VolumeBlurHVCS), nullptr, &csFused) < 0) {
        std::printf("FAIL: shaders\n");
        ++failures;
        return;
    }

    struct {
        float invX, invY, pad0, pad1;
        float maxU, maxV;
        UINT outW, outH;
    } cb{1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h), 0.0f, 0.0f,
         (static_cast<float>(w) - 0.5f) / static_cast<float>(w), (static_cast<float>(h) - 0.5f) / static_cast<float>(h), w, h};
    D3D11_BUFFER_DESC cbDesc{sizeof(cb), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA cbInit{&cb, 0, 0};
    Ptr<ID3D11Buffer> cbBuf;
    device->CreateBuffer(&cbDesc, &cbInit, &cbBuf);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    Ptr<ID3D11SamplerState> samp;
    device->CreateSamplerState(&sd, &samp);
    ID3D11SamplerState* ss[2]{samp, samp};
    ID3D11Buffer* cbs[1]{cbBuf};

    const auto runGame = [&] {
        context->CSSetSamplers(0, 2, ss);
        context->CSSetConstantBuffers(0, 1, cbs);
        Unbind();
        ID3D11ShaderResourceView* srvsH[2]{inTex.srv, depTex.srv};
        ID3D11UnorderedAccessView* uavH = gameTemp.uav;
        context->CSSetShaderResources(0, 2, srvsH);
        context->CSSetUnorderedAccessViews(0, 1, &uavH, nullptr);
        context->CSSetShader(csH, nullptr, 0);
        context->Dispatch((w + 959) / 960, h, 1);
        Unbind();
        ID3D11ShaderResourceView* srvsV[2]{gameTemp.srv, depTex.srv};
        ID3D11UnorderedAccessView* uavV = gameOut.uav;
        context->CSSetShaderResources(0, 2, srvsV);
        context->CSSetUnorderedAccessViews(0, 1, &uavV, nullptr);
        context->CSSetShader(csV, nullptr, 0);
        context->Dispatch(w, (h + 539) / 540, 1);
        Unbind();
    };
    const auto runFused = [&](bool withCopy) {
        context->CSSetSamplers(0, 2, ss);
        context->CSSetConstantBuffers(0, 1, cbs);
        Unbind();
        ID3D11ShaderResourceView* srvs[2]{inTex.srv, depTex.srv};
        ID3D11UnorderedAccessView* uav = withCopy ? fusedTemp.uav : fusedOut.uav;
        context->CSSetShaderResources(0, 2, srvs);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetShader(csFused, nullptr, 0);
        context->Dispatch((w + 31) / 32, (h + 15) / 16, 1);
        Unbind();
        if (withCopy) context->CopyResource(fusedOut.texture, fusedTemp.texture);
    };

    runGame();
    runFused(false);
    const auto g = ReadFloat(gameOut.texture, w, h);
    const auto f = ReadFloat(fusedOut.texture, w, h);
    size_t diffExact = 0, diffTol = 0;
    float maxErr = 0.0f;
    for (size_t i = 0; i < g.size(); ++i) {
        if (std::memcmp(&g[i], &f[i], 4) != 0) ++diffExact;
        const float err = std::fabs(g[i] - f[i]);
        maxErr = std::max(maxErr, err);
        if (err > 1e-6f) ++diffTol;
    }
    const bool ok = diffTol == 0;
    std::printf("%s %ux%u: exact diffs %zu, >1e-6 diffs %zu, maxErr %.3e\n", ok ? "ok  " : "FAIL", w, h, diffExact, diffTol, maxErr);
    if (!ok) ++failures;

    if (bench) {
        const auto time = [&](auto&& fn, const char* name) {
            constexpr int frames = 200;
            D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            Ptr<ID3D11Query> disjoint, begin, end;
            device->CreateQuery(&qd, &disjoint);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            device->CreateQuery(&qd, &begin);
            device->CreateQuery(&qd, &end);
            fn();
            context->Flush();
            context->Begin(disjoint);
            context->End(begin);
            for (int i = 0; i < frames; ++i) fn();
            context->End(end);
            context->End(disjoint);
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
            while (context->GetData(disjoint, &clock, sizeof(clock), 0) != S_OK) Sleep(1);
            UINT64 t0 = 0, t1 = 0;
            while (context->GetData(begin, &t0, sizeof(t0), 0) != S_OK) Sleep(1);
            while (context->GetData(end, &t1, sizeof(t1), 0) != S_OK) Sleep(1);
            const double gpuMs = clock.Disjoint ? -1.0 : 1000.0 * static_cast<double>(t1 - t0) / static_cast<double>(clock.Frequency) / frames;
            std::printf("  %-22s GPU %.4f ms\n", name, gpuMs);
        };
        std::printf("bench %ux%u:\n", w, h);
        time(runGame, "game H+V (990x1/1x570)");
        time([&] { runFused(false); }, "fused 2D (direct)");
        time([&] { runFused(true); }, "fused 2D (+ copy)");
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: VolumeBlurTest <blurH.cso> <blurV.cso> [--hardware] [--bench]\n");
        return 2;
    }
    auto load = [](const char* path, std::vector<char>& out) {
        std::ifstream f(path, std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(f), {});
        return !out.empty();
    };
    if (!load(argv[1], gameBlurH) || !load(argv[2], gameBlurV)) {
        std::printf("failed to load game blur shaders\n");
        return 2;
    }
    bool hardware = false, bench = false;
    for (int i = 3; i < argc; ++i) {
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
        Case(960, 540, 1, true);
        Case(1280, 720, 2, true);
        Case(1920, 1080, 3, true);
        Case(2560, 1440, 4, true);
    } else {
        Case(320, 180, 1, false);
        Case(960, 540, 2, false);
        Case(1280, 720, 3, false);
        Case(1001, 577, 4, false);  // non-multiple of tile and vanilla group sizes
    }
    context->Release();
    device->Release();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
