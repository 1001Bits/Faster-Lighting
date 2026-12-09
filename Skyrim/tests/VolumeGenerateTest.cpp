// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Graphics-card check (no game): our volume generate step against the game's own. The game's generate shader is read from a
// file given on the command line (extracted from the game's shader archive, not shipped). Both run with the same random
// camera, cascades, shadow maps, noise and depth table, on WARP by default (--hardware for the graphics card), for R16F and
// R32F volumes, both shadow-map modes, two and three cascades and point and linear shadow sampling; every froxel of both
// volumes must match bit for bit. The limited variant must match in front of each column's limit and leave the rest alone.
#include <Windows.h>
#include <d3d11.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "g_VolumeGenerateCS.h"
#include "g_VolumeGenerateLimitCS.h"
#include "g_VolumeFusedHalfCS.h"
#include "g_VolumeFusedFloatCS.h"
#include "g_VolumeFusedHalfLimitCS.h"
#include "g_VolumeFusedFloatLimitCS.h"
#include "g_VolumeSumHalfInPlaceNoCopyCS.h"
#include "g_VolumeSumInPlaceNoCopyCS.h"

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
std::vector<char> gameShader;
int failures = 0;

struct Volume {
    Ptr<ID3D11Texture3D> texture;
    Ptr<ID3D11UnorderedAccessView> uav;
};

bool MakeVolume(Volume& v, UINT w, UINT h, UINT d, DXGI_FORMAT format, UINT pixelBytes, std::uint32_t fill) {
    std::vector<std::uint32_t> data((static_cast<size_t>(w) * h * d * pixelBytes + 3) / 4, fill);
    D3D11_TEXTURE3D_DESC desc{w, h, d, 1, format, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_SUBRESOURCE_DATA init{data.data(), w * pixelBytes, w * h * pixelBytes};
    return device->CreateTexture3D(&desc, &init, &v.texture) >= 0 && device->CreateUnorderedAccessView(v.texture, nullptr, &v.uav) >= 0;
}

std::vector<std::uint8_t> Read(ID3D11Texture3D* texture, UINT w, UINT h, UINT d, UINT pixelBytes) {
    D3D11_TEXTURE3D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Ptr<ID3D11Texture3D> staging;
    std::vector<std::uint8_t> out(static_cast<size_t>(w) * h * d * pixelBytes);
    if (device->CreateTexture3D(&desc, nullptr, &staging) < 0) return out;
    context->CopyResource(staging, texture);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (context->Map(staging, 0, D3D11_MAP_READ, 0, &m) < 0) return out;
    for (UINT z = 0; z < d; ++z)
        for (UINT y = 0; y < h; ++y)
            std::memcpy(out.data() + (static_cast<size_t>(z) * h + y) * w * pixelBytes, static_cast<const char*>(m.pData) + z * m.DepthPitch + y * m.RowPitch,
                        w * pixelBytes);
    context->Unmap(staging, 0);
    return out;
}

using Matrix = std::array<std::array<double, 4>, 4>;
Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[i][j] += a[i][k] * b[k][j];
    return r;
}
Matrix Inverse(Matrix m) {
    Matrix r{};
    for (int i = 0; i < 4; ++i) r[i][i] = 1.0;
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int i = c + 1; i < 4; ++i)
            if (std::fabs(m[i][c]) > std::fabs(m[pivot][c])) pivot = i;
        std::swap(m[c], m[pivot]);
        std::swap(r[c], r[pivot]);
        const double inv = 1.0 / m[c][c];
        for (int j = 0; j < 4; ++j) m[c][j] *= inv, r[c][j] *= inv;
        for (int i = 0; i < 4; ++i) {
            if (i == c) continue;
            const double f = m[i][c];
            for (int j = 0; j < 4; ++j) m[i][j] -= f * m[c][j], r[i][j] -= f * r[c][j];
        }
    }
    return r;
}

struct Options {
    UINT w, h, d;
    bool half;
    bool oneShadowMap;
    bool threeCascades;
    D3D11_FILTER shadowFilter;
    unsigned seed;
    bool bench{};
};

void Case(const Options& o) {
    const UINT pixelBytes = o.half ? 2 : 4;
    const DXGI_FORMAT format = o.half ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R32_FLOAT;
    std::mt19937 rng(o.seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const double nearZ = 15.0, farZ = 353840.0, reach = 8000.0;

    // Camera (column vectors: clip = P * V * world): a random position and direction.
    const double yaw = unit(rng) * 6.283, pitch = (unit(rng) - 0.5) * 0.6;
    const double fx = std::cos(pitch) * std::sin(yaw), fy = std::cos(pitch) * std::cos(yaw), fz = std::sin(pitch);
    const double rx = std::cos(yaw), ry = -std::sin(yaw), rz = 0.0;  // right
    const double ux = ry * fz - rz * fy, uy = rz * fx - rx * fz, uz = rx * fy - ry * fx;  // up = right x forward
    const double px = (unit(rng) - 0.5) * 2000.0, py = (unit(rng) - 0.5) * 2000.0, pz = unit(rng) * 300.0;
    const Matrix view{{{rx, ry, rz, -(rx * px + ry * py + rz * pz)},
                       {ux, uy, uz, -(ux * px + uy * py + uz * pz)},
                       {fx, fy, fz, -(fx * px + fy * py + fz * pz)},
                       {0, 0, 0, 1}}};
    const double t = std::tan(0.5 * 1.3), aspect = 16.0 / 9.0;
    const Matrix projection{{{1.0 / (t * aspect), 0, 0, 0}, {0, 1.0 / t, 0, 0}, {0, 0, farZ / (farZ - nearZ), -nearZ * farZ / (farZ - nearZ)}, {0, 0, 1, 0}}};
    const Matrix inverse = Inverse(Multiply(projection, view));

    std::array<std::array<float, 4>, 24> c{};
    const auto row = [&](int at, double a, double b, double cc, double d) {
        c[at] = {static_cast<float>(a), static_cast<float>(b), static_cast<float>(cc), static_cast<float>(d)};
    };
    row(2, view[2][0], view[2][1], view[2][2], view[2][3]);  // view depth
    row(3, 0, 0, 0, 1);
    for (int i = 0; i < 4; ++i) row(4 + i, inverse[i][0], inverse[i][1], inverse[i][2], inverse[i][3]);
    // Three cascades: world -> shadow-map uv and depth, each covering a wider square around the camera.
    const double spans[3] = {1500.0, 5000.0, 9000.0};
    for (int k = 0; k < 3; ++k) {
        const double s = 0.5 / spans[k], a = unit(rng) * 0.4;
        row(8 + 3 * k, s * std::cos(a), s * std::sin(a), 0.0, 0.5 - s * (px * std::cos(a) + py * std::sin(a)));
        row(9 + 3 * k, -s * std::sin(a), s * std::cos(a), 0.0, 0.5 - s * (-px * std::sin(a) + py * std::cos(a)));
        row(10 + 3 * k, 0.0, 0.0, 0.5 / 4000.0, 0.5 - 0.5 / 4000.0 * pz);
    }
    row(17, spans[0], spans[1], reach, o.threeCascades ? 3.0 : 2.0);
    row(18, o.oneShadowMap ? 1.0 : 0.0, 0, 0, 0);
    row(19, unit(rng) - 0.5, unit(rng) - 0.5, -unit(rng), 0);
    row(20, o.w, o.h, o.d, 0);
    row(21, unit(rng) * 5000.0, unit(rng) * 5000.0, unit(rng) * 500.0, 0.3 + unit(rng));
    row(22, 0, 0, 0, static_cast<double>(rng() % 8));
    row(23, 0.3 + 0.5 * unit(rng), 0.2 + 0.6 * unit(rng), 0.2 + 0.7 * unit(rng), 0);

    D3D11_BUFFER_DESC cbDesc{sizeof(c), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA cbInit{c.data(), 0, 0};
    Ptr<ID3D11Buffer> constants;
    device->CreateBuffer(&cbDesc, &cbInit, &constants);

    // Shadow maps (3 cascades of random depths), the depth table (froxel slice -> device depth, spread over the reach) and noise.
    const UINT shadowSize = 256;
    std::vector<float> shadow(static_cast<size_t>(shadowSize) * shadowSize * 3);
    D3D11_TEXTURE2D_DESC shadowDesc{shadowSize, shadowSize, 1, 3, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::array<Ptr<ID3D11Texture2D>, 2> shadowTex;
    std::array<Ptr<ID3D11ShaderResourceView>, 2> shadowSrv;
    for (int m = 0; m < 2; ++m) {
        for (auto& v : shadow) v = static_cast<float>(unit(rng));
        std::array<D3D11_SUBRESOURCE_DATA, 3> init{};
        for (UINT s = 0; s < 3; ++s) init[s] = {shadow.data() + static_cast<size_t>(s) * shadowSize * shadowSize, shadowSize * 4, 0};
        device->CreateTexture2D(&shadowDesc, init.data(), &shadowTex[m]);
        device->CreateShaderResourceView(shadowTex[m], nullptr, &shadowSrv[m]);
    }
    std::vector<float> table(4096);
    for (size_t i = 0; i < table.size(); ++i) {
        const double z = nearZ * std::pow(reach * 1.5 / nearZ, static_cast<double>(i) / (table.size() - 1));
        table[i] = static_cast<float>(farZ / (farZ - nearZ) - nearZ * farZ / (farZ - nearZ) / z);
    }
    D3D11_TEXTURE1D_DESC tableDesc{static_cast<UINT>(table.size()), 1, 1, DXGI_FORMAT_R32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA tableInit{table.data(), 0, 0};
    Ptr<ID3D11Texture1D> tableTex;
    Ptr<ID3D11ShaderResourceView> tableSrv;
    device->CreateTexture1D(&tableDesc, &tableInit, &tableTex);
    device->CreateShaderResourceView(tableTex, nullptr, &tableSrv);
    const UINT noiseSize = 32;
    std::vector<std::uint32_t> noise(static_cast<size_t>(noiseSize) * noiseSize * noiseSize);
    for (auto& v : noise) v = rng();
    D3D11_TEXTURE3D_DESC noiseDesc{noiseSize, noiseSize, noiseSize, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA noiseInit{noise.data(), noiseSize * 4, noiseSize * noiseSize * 4};
    Ptr<ID3D11Texture3D> noiseTex;
    Ptr<ID3D11ShaderResourceView> noiseSrv;
    device->CreateTexture3D(&noiseDesc, &noiseInit, &noiseTex);
    device->CreateShaderResourceView(noiseTex, nullptr, &noiseSrv);

    // Per-column slice limits for the limited variant (random, including 0 and the full depth).
    std::vector<std::uint32_t> limits(static_cast<size_t>(o.w) * o.h);
    for (auto& v : limits) v = rng() % (o.d + 1);
    D3D11_TEXTURE2D_DESC limitDesc{o.w, o.h, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA limitInit{limits.data(), o.w * 4, 0};
    Ptr<ID3D11Texture2D> limitTex;
    Ptr<ID3D11ShaderResourceView> limitSrv;
    device->CreateTexture2D(&limitDesc, &limitInit, &limitTex);
    device->CreateShaderResourceView(limitTex, nullptr, &limitSrv);

    const auto sampler = [](D3D11_FILTER filter, D3D11_TEXTURE_ADDRESS_MODE address) {
        D3D11_SAMPLER_DESC desc{filter, address, address, address, 0.0f, 1, D3D11_COMPARISON_NEVER, {0, 0, 0, 0}, 0.0f, D3D11_FLOAT32_MAX};
        ID3D11SamplerState* s = nullptr;
        device->CreateSamplerState(&desc, &s);
        return s;
    };
    std::array<Ptr<ID3D11SamplerState>, 4> samplers;
    samplers[0].p = sampler(o.shadowFilter, D3D11_TEXTURE_ADDRESS_CLAMP);
    samplers[1].p = sampler(o.shadowFilter, D3D11_TEXTURE_ADDRESS_CLAMP);
    samplers[2].p = sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP);
    samplers[3].p = sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP);

    Ptr<ID3D11ComputeShader> game, ours, limited, fused, fusedLim, sumNoCopy;
    if (device->CreateComputeShader(gameShader.data(), gameShader.size(), nullptr, &game) < 0 ||
        device->CreateComputeShader(g_VolumeGenerateCS, sizeof(g_VolumeGenerateCS), nullptr, &ours) < 0 ||
        device->CreateComputeShader(g_VolumeGenerateLimitCS, sizeof(g_VolumeGenerateLimitCS), nullptr, &limited) < 0 ||
        device->CreateComputeShader(o.half ? g_VolumeFusedHalfCS : g_VolumeFusedFloatCS,
                                    o.half ? sizeof(g_VolumeFusedHalfCS) : sizeof(g_VolumeFusedFloatCS), nullptr, &fused) < 0 ||
        device->CreateComputeShader(o.half ? g_VolumeFusedHalfLimitCS : g_VolumeFusedFloatLimitCS,
                                    o.half ? sizeof(g_VolumeFusedHalfLimitCS) : sizeof(g_VolumeFusedFloatLimitCS), nullptr, &fusedLim) < 0 ||
        device->CreateComputeShader(o.half ? g_VolumeSumHalfInPlaceNoCopyCS : g_VolumeSumInPlaceNoCopyCS,
                                    o.half ? sizeof(g_VolumeSumHalfInPlaceNoCopyCS) : sizeof(g_VolumeSumInPlaceNoCopyCS), nullptr, &sumNoCopy) < 0) {
        std::printf("FAIL: shaders\n");
        ++failures;
        return;
    }
    constexpr std::uint32_t sentinel = 0x7E007E00u;  // a value neither shader writes: untouched froxels keep it
    std::array<Volume, 8> v;  // game u0/u1, ours u0/u1, limited u0/u1, fused u0, fusedLim u0
    for (auto& x : v)
        if (!MakeVolume(x, o.w, o.h, o.d, format, pixelBytes, sentinel)) {
            std::printf("FAIL: volumes\n");
            ++failures;
            return;
        }
    const auto run = [&](ID3D11ComputeShader* shader, Volume& a, Volume& b, bool limit) {
        ID3D11ShaderResourceView* srvs[5]{shadowSrv[0], shadowSrv[1], tableSrv, noiseSrv, limit ? limitSrv.p : nullptr};
        ID3D11SamplerState* ss[4]{samplers[0], samplers[1], samplers[2], samplers[3]};
        ID3D11UnorderedAccessView* uavs[2]{a.uav, b.uav};
        ID3D11Buffer* cb = constants;
        context->CSSetShaderResources(0, 5, srvs);
        context->CSSetSamplers(0, 4, ss);
        context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetShader(shader, nullptr, 0);
        context->Dispatch((o.w + 31) / 32, (o.h + 31) / 32, o.d);
        ID3D11UnorderedAccessView* none[2]{};
        context->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    };
    run(game, v[0], v[1], false);
    run(ours, v[2], v[3], false);
    run(limited, v[4], v[5], true);
    // Run fused Generate+Sum (both full and limited) on covered columns ((w>>5)<<5, (h>>5)<<5).
    const UINT covW = (o.w >> 5) << 5, covH = (o.h >> 5) << 5;
    const auto runFused = [&](ID3D11ComputeShader* shader, Volume& dst, bool limit) {
        ID3D11ShaderResourceView* srvs[5]{shadowSrv[0], shadowSrv[1], tableSrv, noiseSrv, limit ? limitSrv.p : nullptr};
        ID3D11SamplerState* ss[4]{samplers[0], samplers[1], samplers[2], samplers[3]};
        ID3D11UnorderedAccessView* uav = dst.uav;
        ID3D11Buffer* cb = constants;
        context->CSSetShaderResources(0, 5, srvs);
        context->CSSetSamplers(0, 4, ss);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetShader(shader, nullptr, 0);
        context->Dispatch(covW >> 3, covH >> 3, 1);
        ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    };
    runFused(fused, v[6], false);
    runFused(fusedLim, v[7], true);
    const auto g0 = Read(v[0].texture, o.w, o.h, o.d, pixelBytes), g1 = Read(v[1].texture, o.w, o.h, o.d, pixelBytes);
    const auto o0 = Read(v[2].texture, o.w, o.h, o.d, pixelBytes), o1 = Read(v[3].texture, o.w, o.h, o.d, pixelBytes);
    const auto l0 = Read(v[4].texture, o.w, o.h, o.d, pixelBytes), l1 = Read(v[5].texture, o.w, o.h, o.d, pixelBytes);
    // Also sum v[0] in-place with our proven sum shader so we have the exact summed reference for v[6] and v[7]!
    {
        const UINT shape[4]{covW, covH, o.d, o.d & 1u};
        D3D11_BUFFER_DESC sd{sizeof(shape), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA si{shape, 0, 0};
        Ptr<ID3D11Buffer> sb;
        device->CreateBuffer(&sd, &si, &sb);
        ID3D11Buffer* cb = sb;
        ID3D11UnorderedAccessView* uav = v[0].uav;
        context->CSSetConstantBuffers(0, 1, &cb);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->CSSetShader(sumNoCopy, nullptr, 0);
        context->Dispatch(covW >> 3, covH >> 3, 1);
        ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    }
    const auto refSum = Read(v[0].texture, o.w, o.h, o.d, pixelBytes);
    const auto f0 = Read(v[6].texture, o.w, o.h, o.d, pixelBytes);
    const auto fl0 = Read(v[7].texture, o.w, o.h, o.d, pixelBytes);

    size_t cells = static_cast<size_t>(o.w) * o.h * o.d, differ = 0, differCopy = 0, limitedWrong = 0, fusedWrong = 0, fusedLimWrong = 0, written = 0,
           nonZero = 0, shaded = 0;
    std::uint32_t sentinelBits = 0;
    std::memcpy(&sentinelBits, &sentinel, pixelBytes);
    for (size_t i = 0; i < cells; ++i) {
        std::uint32_t a = 0, b = 0, a1 = 0, b1 = 0, l = 0, lc = 0, rs = 0, fv = 0, flv = 0;
        std::memcpy(&a, &g0[i * pixelBytes], pixelBytes);
        std::memcpy(&b, &o0[i * pixelBytes], pixelBytes);
        std::memcpy(&a1, &g1[i * pixelBytes], pixelBytes);
        std::memcpy(&b1, &o1[i * pixelBytes], pixelBytes);
        std::memcpy(&l, &l0[i * pixelBytes], pixelBytes);
        std::memcpy(&lc, &l1[i * pixelBytes], pixelBytes);
        std::memcpy(&rs, &refSum[i * pixelBytes], pixelBytes);
        std::memcpy(&fv, &f0[i * pixelBytes], pixelBytes);
        std::memcpy(&flv, &fl0[i * pixelBytes], pixelBytes);
        differ += a != b;
        differCopy += a1 != b1;
        written += a != sentinelBits;
        nonZero += (a & (o.half ? 0x7FFFu : 0x7FFFFFFFu)) != 0;
        const size_t column = i % (static_cast<size_t>(o.w) * o.h), z = i / (static_cast<size_t>(o.w) * o.h);
        const UINT cx = static_cast<UINT>(column % o.w), cy = static_cast<UINT>(column / o.w);
        const bool inside = z < limits[column];
        if (inside ? (l != a || lc != a1) : (l != sentinelBits || lc != sentinelBits)) ++limitedWrong;
        if (cx < covW && cy < covH) {
            if (fv != rs) ++fusedWrong;
            if (inside ? (flv != rs) : (flv != sentinelBits)) ++fusedLimWrong;
        }
        shaded += inside;
    }
    const bool guard = written == cells && nonZero > cells / 8;
    const bool ok = guard && differ == 0 && differCopy == 0 && limitedWrong == 0 && fusedWrong == 0 && fusedLimWrong == 0;
    std::printf("%s %ux%ux%u %s, %s, %s cascades, %s shadows: differ %zu, copy %zu, limited %zu, fused %zu, fusedLim %zu (non-zero %zu)\n",
                ok ? "ok  " : "FAIL", o.w, o.h, o.d, o.half ? "R16F" : "R32F", o.oneShadowMap ? "one shadow map" : "two shadow maps",
                o.threeCascades ? "three" : "two", o.shadowFilter == D3D11_FILTER_MIN_MAG_MIP_POINT ? "point" : "linear", differ, differCopy,
                limitedWrong, fusedWrong, fusedLimWrong, nonZero);
    if (!ok) ++failures;
    if (o.bench) {
        const UINT shape[4]{covW, covH, o.d, o.d & 1u};
        D3D11_BUFFER_DESC sd{sizeof(shape), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA si{shape, 0, 0};
        Ptr<ID3D11Buffer> sb;
        device->CreateBuffer(&sd, &si, &sb);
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
            std::printf("  %-26s GPU %.4f ms\n", name, gpuMs);
        };
        std::printf("bench %ux%ux%u %s:\n", o.w, o.h, o.d, o.half ? "R16F" : "R32F");
        time([&] { run(game, v[0], v[1], false); }, "game generate only");
        time([&] {
            run(game, v[0], v[1], false);
            ID3D11Buffer* cb = sb;
            ID3D11UnorderedAccessView* uav = v[0].uav;
            context->CSSetConstantBuffers(0, 1, &cb);
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShader(sumNoCopy, nullptr, 0);
            context->Dispatch(covW >> 3, covH >> 3, 1);
            ID3D11UnorderedAccessView* none = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        }, "game gen + 1vol sum");
        time([&] { runFused(fused, v[6], false); }, "fused gen+sum (full)");
        time([&] { runFused(fusedLim, v[7], true); }, "fused gen+sum (~50% lim)");
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: VolumeGenerateTest <game generate shader .cso> [--hardware]\n");
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    gameShader.assign(std::istreambuf_iterator<char>(file), {});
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
        Case({224, 128, 70, true, false, true, D3D11_FILTER_MIN_MAG_MIP_LINEAR, 11, true});
        Case({320, 192, 90, true, false, true, D3D11_FILTER_MIN_MAG_MIP_LINEAR, 12, true});
        context->Release();
        device->Release();
        return failures ? 1 : 0;
    }
    unsigned seed = 11;
    for (const bool half : {true, false})
        for (const bool one : {false, true})
            for (const bool three : {true, false})
                for (const auto filter : {D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_FILTER_MIN_MAG_MIP_LINEAR}) {
                    Case({224, 128, 70, half, one, three, filter, seed++});  // the game's default quality (1440p)
                    if (half && !one) Case({100, 70, 45, half, one, three, filter, seed++});  // partial groups, odd slices
                }
    Case({320, 192, 90, true, false, true, D3D11_FILTER_MIN_MAG_MIP_LINEAR, seed++});  // the game's high quality
    context->Release();
    device->Release();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
