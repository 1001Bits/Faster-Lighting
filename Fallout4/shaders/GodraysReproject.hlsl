// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT

cbuffer ReprojCB : register(b0) {
    row_major float4x4 g_reprojMat;  // inv(curViewProj) * prevViewProj
    float2 g_uvScale;                // activeViewport / cacheTexSize
    float2 g_depthUvScale;           // activeViewport / depthTexSize
    float2 g_uvClampMin;             // 0.5 / activeViewport
    float2 g_uvClampMax;             // 1.0 - 0.5 / activeViewport
    float2 g_texelSize;              // 1.0 / cacheTexSize
    float2 g_pad;
};

Texture2D<float4> tGodrays : register(t0);
#ifdef MSAA_DEPTH
Texture2DMS<float> tSceneDepth : register(t1);
#else
Texture2D<float> tSceneDepth : register(t1);
#endif
Texture2D<float> tPrevDepth : register(t2);

SamplerState sLinear : register(s0);
SamplerState sPoint : register(s1);

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

struct CompositeOut {
    float4 color : SV_TARGET0;
    float depth : SV_TARGET1;
};

VSOut FullscreenVS(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

CompositeOut CompositePS(VSOut input) {
    CompositeOut o;
    o.color = float4(tGodrays.Load(int3(int2(input.pos.xy), 0)).rgb, 1.0f);
#ifdef MSAA_DEPTH
    o.depth = tSceneDepth.Load(int2(input.pos.xy), 0).x;
#else
    o.depth = tSceneDepth.SampleLevel(sPoint, input.uv * g_depthUvScale, 0).x;
#endif
    return o;
}

float4 ReprojectPS(VSOut input) : SV_TARGET {
#ifdef MSAA_DEPTH
    float rawZ = tSceneDepth.Load(int2(input.pos.xy), 0).x;
#else
    float rawZ = tSceneDepth.SampleLevel(sPoint, input.uv * g_depthUvScale, 0).x;
#endif
    float2 ndc = input.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    float4 prevClip = mul(float4(ndc, rawZ, 1.0f), g_reprojMat);
    float invW = 1.0f / max(abs(prevClip.w), 1e-6f);
    float2 prevNdc = prevClip.xy * invW;
    float expectedPrevZ = prevClip.z * invW;
    float2 prevVpUv = (prevClip.w > 1e-6f) ? (prevNdc * float2(0.5f, -0.5f) + 0.5f) : input.uv;
    prevVpUv = clamp(prevVpUv, g_uvClampMin, g_uvClampMax);
    float2 prevTexUv = prevVpUv * g_uvScale;

    bool curIsSky = (rawZ >= 0.9999f);
    float prevZ = tPrevDepth.SampleLevel(sPoint, prevTexUv, 0).x;
    bool prevIsSky = (prevZ >= 0.9999f);

    float3 gr = tGodrays.SampleLevel(sLinear, prevTexUv, 0).rgb;
    if (curIsSky) {
        [branch]
        if (!prevIsSky) {
            static const float2 kOffs[8] = {
                float2(-2.0f, 0.0f), float2(2.0f, 0.0f), float2(0.0f, -2.0f), float2(0.0f, 2.0f),
                float2(-5.0f, 0.0f), float2(5.0f, 0.0f), float2(0.0f, -5.0f), float2(0.0f, 5.0f),
            };
            float2 minTex = g_uvClampMin * g_uvScale;
            float2 maxTex = g_uvClampMax * g_uvScale;
            [unroll]
            for (int i = 0; i < 8; ++i) {
                float2 candUv = clamp(prevTexUv + kOffs[i] * g_texelSize, minTex, maxTex);
                if (tPrevDepth.SampleLevel(sPoint, candUv, 0).x >= 0.9999f) {
                    gr = tGodrays.SampleLevel(sLinear, candUv, 0).rgb;
                    break;
                }
            }
        }
        return float4(gr, 1.0f);
    }

    float dExp = 1.0f / max(1.0f - expectedPrevZ, 1e-5f);
    float dPrev = 1.0f / max(1.0f - prevZ, 1e-5f);
    float relDiff = prevIsSky ? 1.0f : (abs(dExp - dPrev) / max(dExp, dPrev));

    [branch]
    if (relDiff > 0.15f) {
        static const float2 kOffs[8] = {
            float2(-2.0f, 0.0f), float2(2.0f, 0.0f), float2(0.0f, -2.0f), float2(0.0f, 2.0f),
            float2(-5.0f, 0.0f), float2(5.0f, 0.0f), float2(0.0f, -5.0f), float2(0.0f, 5.0f),
        };
        float bestDiff = relDiff;
        float2 bestUv = prevTexUv;
        float2 minTex = g_uvClampMin * g_uvScale;
        float2 maxTex = g_uvClampMax * g_uvScale;
        [unroll]
        for (int i = 0; i < 8; ++i) {
            float2 candUv = clamp(prevTexUv + kOffs[i] * g_texelSize, minTex, maxTex);
            float candZ = tPrevDepth.SampleLevel(sPoint, candUv, 0).x;
            if (candZ >= 0.9999f) continue;
            float dCand = 1.0f / max(1.0f - candZ, 1e-5f);
            float diff = abs(dExp - dCand) / max(dExp, dCand);
            if (diff < bestDiff) {
                bestDiff = diff;
                bestUv = candUv;
            }
        }
        gr = tGodrays.SampleLevel(sLinear, bestUv, 0).rgb;
    }
    return float4(gr, 1.0f);
}
