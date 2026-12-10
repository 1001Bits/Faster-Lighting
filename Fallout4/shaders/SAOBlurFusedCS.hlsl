// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Fused 2D groupshared SAO bilateral blur compute shader for Fallout 4.
// Replaces vanilla's two-pass ISSAOBlurHCS (972x1) + ISSAOBlurVCS (1x552 uncoalesced vertical!)
// with a single 2D tile dispatch (16x16 threads, 6-px apron on all 4 sides = 28x28 tile)
// executing the exact same 7-tap depth-aware separable weights (-6,-4,-2,0,+2,+4,+6).

cbuffer ScreenInfo : register(b0) {
    float4 g_ScreenInfos;  // x=width, y=height
};

Texture2D<float4> tSource : register(t0);
RWTexture2D<float4> uDest : register(u0);

// 28x28 tile: 16x16 interior + 6-px apron on each side
groupshared float2 gs_In[28][28];   // (ao, packedDepth)
groupshared float2 gs_Mid[28][16];  // H-blurred (ao, packedDepth) for 28 rows x 16 cols

static const float W0 = 0.153170f;
static const float W2 = 0.444893f;
static const float W4 = 0.422649f;
static const float W6 = 0.392902f;

float BilateralTap(float2 center, float2 tap, float baseW, inout float wSum) {
    float dw = max(1.0f - abs(tap.y - center.y) * 2000.0f, 0.0f);
    float w = dw * baseW;
    wSum += w;
    return tap.x * w;
}

[numthreads(16, 16, 1)]
void main(uint3 groupID : SV_GroupID, uint3 localID : SV_GroupThreadID, uint flatID : SV_GroupIndex) {
    int2 dims = int2((uint)g_ScreenInfos.x, (uint)g_ScreenInfos.y);
    int2 base = int2(groupID.xy) * 16 - int2(6, 6);

    // 1. Load 28x28 = 784 samples cooperatively across 256 threads (~3 loads/thread)
    for (uint idx = flatID; idx < 784u; idx += 256u) {
        uint ly = idx / 28u;
        uint lx = idx - ly * 28u;
        int2 coord = base + int2(lx, ly);
        float3 s = tSource.Load(int3(coord, 0)).xyz;
        float depth = dot(s.yz, float2(0.996109f, 0.003891f));
        gs_In[ly][lx] = float2(s.x, depth);
    }

    GroupMemoryBarrierWithGroupSync();

    // 2. Horizontal 7-tap bilateral blur for all 28 rows x 16 interior columns (448 pixels)
    for (uint idx2 = flatID; idx2 < 448u; idx2 += 256u) {
        uint ly = idx2 >> 4;     // 0..27
        uint col = idx2 & 15u;   // 0..15
        uint lx = col + 6u;      // 6..21
        float2 c = gs_In[ly][lx];
        if (c.y == 1.0f) {
            gs_Mid[ly][col] = float2(0.0f, 1.0f);
        } else {
            float wSum = W0;
            float acc = c.x * W0;
            acc += BilateralTap(c, gs_In[ly][lx - 6u], W6, wSum);
            acc += BilateralTap(c, gs_In[ly][lx - 4u], W4, wSum);
            acc += BilateralTap(c, gs_In[ly][lx - 2u], W2, wSum);
            acc += BilateralTap(c, gs_In[ly][lx + 2u], W2, wSum);
            acc += BilateralTap(c, gs_In[ly][lx + 4u], W4, wSum);
            acc += BilateralTap(c, gs_In[ly][lx + 6u], W6, wSum);
            gs_Mid[ly][col] = float2(acc / (wSum + 0.0001f), c.y);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    // 3. Vertical 7-tap bilateral blur for the 16x16 interior output pixels
    int2 outPx = int2(groupID.xy) * 16 + int2(localID.xy);
    if (outPx.x < dims.x && outPx.y < dims.y) {
        uint ly = localID.y + 6u;
        uint col = localID.x;
        float2 c = gs_Mid[ly][col];
        if (c.y == 1.0f) {
            uDest[outPx] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        } else {
            float wSum = W0;
            float acc = c.x * W0;
            acc += BilateralTap(c, gs_Mid[ly - 6u][col], W6, wSum);
            acc += BilateralTap(c, gs_Mid[ly - 4u][col], W4, wSum);
            acc += BilateralTap(c, gs_Mid[ly - 2u][col], W2, wSum);
            acc += BilateralTap(c, gs_Mid[ly + 2u][col], W2, wSum);
            acc += BilateralTap(c, gs_Mid[ly + 4u][col], W4, wSum);
            acc += BilateralTap(c, gs_Mid[ly + 6u][col], W6, wSum);
            float res = acc / (wSum + 0.0001f);
            uDest[outPx] = float4(res, res, res, res);
        }
    }
}
