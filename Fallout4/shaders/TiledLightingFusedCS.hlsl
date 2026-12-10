// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Fused single-pass Tiled Deferred Lighting compute shader for Fallout 4.
// Replaces vanilla's 3-pass pipeline (4x4 DepthMinMax -> NxN TileCull -> 8x8 TileShade)
// with a single 8x8 (64-thread, 2-warp) dispatch using:
//   - Single depth fetch per pixel
//   - Groupshared tile [minZ, maxZ] + exact 32-bit 2.5D Z-occupancy bitmask
//   - Tile frustum planes computed once per tile in TGSM
//   - Per-pixel range/attenuation and backface (NdotL <= 0) early-outs before PBR shading

#if VR
cbuffer TileParams : register(b0) {
    float4 cb0_NearFar;      // x=near, y=far, z=invW, w=invH
    float4 cb0_Frustum[2];   // [eye]: x=left, y=right, z=top, w=bottom
    float4 cb0_Counts;       // x=numLights, y=scale, z=tilesX (both eyes), w=tilesY
    float4 cb0_TileStep[2];  // [eye]: x=tileStepX, y=tileStepY
#if AMBIENT
    float4 cb0_Ambient0;
    float4 cb0_Ambient1;
    float4 cb0_Ambient2;
#endif
};

cbuffer PerFrame : register(b12) {
    float4 cb12_Pad[32];
    float4 cb12_InvProjWorld[8];  // [0..3]=eye0, [4..7]=eye1
    float4 cb12_InvProjFP[8];     // [0..3]=eye0, [4..7]=eye1
    float4 cb12_HairParams;       // x=specScale, y=specExp, z=diffScale, w=diffExp
    float4 cb12_HairShift;        // x=shift1, y=shift0
};

struct LightRecord {
    uint flags;
    float3 pos0;
    uint pad0;
    float3 pos1;
    uint pad1;
    float radius;
    float3 color;
    float3 falloff;  // x=offset, y=scale, z=exp
};
#else
cbuffer TileParams : register(b0) {
    float4 cb0_NearFar;      // x=near, y=far, z=tilesX, w=0
    float4 cb0_Frustum;      // x=left, y=right, z=top, w=bottom
    float4 cb0_Counts;       // x=numLights, y=scale, z=tilesX, w=tilesY
    float4 cb0_ScreenStep;   // x=invW, y=invH, z=tileStepX, w=tileStepY
#if AMBIENT
    float4 cb0_Ambient0;
    float4 cb0_Ambient1;
    float4 cb0_Ambient2;
#endif
};

cbuffer PerFrame : register(b12) {
    float4 cb12_Pad[20];
    float4 cb12_InvProjWorld[4];
    float4 cb12_InvProjFP[4];
    float4 cb12_HairParams;  // x=specScale, y=specExp, z=diffScale, w=diffExp
    float4 cb12_HairShift;   // x=shift1, y=shift0
};

struct LightRecord {
    uint flags;
    float3 pos;
    float radius;
    float3 color;
    float3 falloff;  // x=offset, y=scale, z=exp
    uint pad;
};
#endif

Texture2D<float4> tDepth : register(t0);
Texture2D<float4> tGBuf1 : register(t1);
Texture2D<float4> tNormal : register(t2);
Texture2D<float4> tMaterial : register(t4);
StructuredBuffer<LightRecord> tLights : register(t6);

RWTexture2D<float4> uDiffuse : register(u0);
RWTexture2D<float4> uSpecular : register(u1);

groupshared float gs_MinZ;
groupshared float gs_MaxZ;
groupshared uint gs_DepthMask;
groupshared uint gs_LightCount;
groupshared uint gs_LightIndices[128];
groupshared float gs_RedMin[64];
groupshared float gs_RedMax[64];
groupshared float4 gs_PlanesXZ;  // xy = left (nx, nz), zw = right (nx, nz)
groupshared float4 gs_PlanesYZ;  // xy = top (ny, nz), zw = bottom (ny, nz)

float3 ReconstructViewPos(uint2 px, float d
#if VR
    , uint eye
#endif
) {
    float4 clip;
#if VR
    float u = (float)px.x * cb0_NearFar.z - (eye != 0u ? 0.5f : 0.0f);
    float v = 1.0f - (float)px.y * cb0_NearFar.w;
    clip.x = u * 4.0f - 1.0f;
    clip.y = v * 2.0f - 1.0f;
    clip.w = 1.0f;
    uint base = eye * 4u;
    float4 r0, r1, r2, r3;
    if (d <= 0.01f) {
        clip.z = d * 100.0f;
        r0 = cb12_InvProjFP[base + 0u];
        r1 = cb12_InvProjFP[base + 1u];
        r2 = cb12_InvProjFP[base + 2u];
        r3 = cb12_InvProjFP[base + 3u];
    } else {
        clip.z = d * 1.01f - 0.01f;
        r0 = cb12_InvProjWorld[base + 0u];
        r1 = cb12_InvProjWorld[base + 1u];
        r2 = cb12_InvProjWorld[base + 2u];
        r3 = cb12_InvProjWorld[base + 3u];
    }
#else
    clip.x = (float)px.x * cb0_ScreenStep.x * 2.0f - 1.0f;
    clip.y = (1.0f - cb0_ScreenStep.y * (float)px.y) * 2.0f - 1.0f;
    clip.w = 1.0f;
    float4 r0, r1, r2, r3;
    if (d <= 0.01f) {
        clip.z = d * 100.0f;
        r0 = cb12_InvProjFP[0];
        r1 = cb12_InvProjFP[1];
        r2 = cb12_InvProjFP[2];
        r3 = cb12_InvProjFP[3];
    } else {
        clip.z = d * 1.01f - 0.01f;
        r0 = cb12_InvProjWorld[0];
        r1 = cb12_InvProjWorld[1];
        r2 = cb12_InvProjWorld[2];
        r3 = cb12_InvProjWorld[3];
    }
#endif
    float3 vPos;
    vPos.x = dot(r0, clip);
    vPos.y = dot(r1, clip);
    vPos.z = dot(r2, clip);
    float w = dot(r3, clip);
    return vPos / w;
}

float EvalAttenRaw(float dist, float radius, float3 falloff) {
    float t = saturate(dist / radius);
    float curve = saturate(falloff.y * exp2(log2(t) * falloff.z) + falloff.x);
    return 1.0f - curve;
}

[numthreads(8, 8, 1)]
void main(uint3 groupID : SV_GroupID, uint3 localID : SV_GroupThreadID, uint flatID : SV_GroupIndex) {
    uint2 px = groupID.xy * 8u + localID.xy;
    uint numLights = (uint)cb0_Counts.x;

    // Load depth once and reconstruct viewPos (reused directly during shading)
    float d = tDepth.Load(int3(px, 0)).x;
#if VR
    uint eye = ((float)px.x * cb0_NearFar.z >= 0.5f) ? 1u : 0u;
    uint tileEye = ((float)(groupID.x * 8u) * cb0_NearFar.z >= 0.5f) ? 1u : 0u;
    float3 viewPos = ReconstructViewPos(px, d, eye);
#else
    float3 viewPos = ReconstructViewPos(px, d);
#endif
    float clampedZ = clamp(viewPos.z, cb0_NearFar.x, cb0_NearFar.y);

    // 1. Atomic-free parallel reduction of tile [minZ, maxZ] + tile frustum planes
    if (numLights > 0u) {
        gs_RedMin[flatID] = clampedZ;
        gs_RedMax[flatID] = clampedZ;
        if (flatID == 0u) {
            gs_LightCount = 0u;
            gs_DepthMask = 0u;
            uint tilesY = (uint)cb0_Counts.w;
            uint tileYFlip = tilesY - groupID.y - 1u;
            float4 edges;
#if VR
            uint halfTilesX = ((uint)cb0_Counts.z) >> 1u;
            uint localTileX = groupID.x % max(halfTilesX, 1u);
            float4 fr = cb0_Frustum[tileEye];
            float2 step = cb0_TileStep[tileEye].xy;
            edges.x = fr.x + (float)localTileX * step.x;             // left
            edges.y = fr.x + (float)(localTileX + 1u) * step.x;      // right
            edges.z = fr.w + (float)(tileYFlip + 1u) * step.y;       // top
            edges.w = fr.w + (float)tileYFlip * step.y;              // bottom
#else
            edges.x = cb0_Frustum.x + (float)groupID.x * cb0_ScreenStep.z;          // left
            edges.y = cb0_Frustum.x + (float)(groupID.x + 1u) * cb0_ScreenStep.z;   // right
            edges.z = cb0_Frustum.w + (float)(tileYFlip + 1u) * cb0_ScreenStep.w;   // top
            edges.w = cb0_Frustum.w + (float)tileYFlip * cb0_ScreenStep.w;          // bottom
#endif
            float4 invLen = rsqrt(edges * edges + 1.0f);
            gs_PlanesXZ = float4(invLen.x, -edges.x * invLen.x, -invLen.y, edges.y * invLen.y);
            gs_PlanesYZ = float4(-invLen.z, edges.z * invLen.z, invLen.w, -edges.w * invLen.w);
        }
        GroupMemoryBarrierWithGroupSync();

        // 64 -> 8 -> 1 atomic-free reduction
        if (flatID < 8u) {
            uint base = flatID * 8u;
            float mn = gs_RedMin[base];
            float mx = gs_RedMax[base];
            [unroll]
            for (uint k = 1u; k < 8u; ++k) {
                mn = min(mn, gs_RedMin[base + k]);
                mx = max(mx, gs_RedMax[base + k]);
            }
            gs_RedMin[flatID] = mn;
            gs_RedMax[flatID] = mx;
        }
        GroupMemoryBarrierWithGroupSync();

        if (flatID == 0u) {
            float mn = gs_RedMin[0];
            float mx = gs_RedMax[0];
            [unroll]
            for (uint k = 1u; k < 8u; ++k) {
                mn = min(mn, gs_RedMin[k]);
                mx = max(mx, gs_RedMax[k]);
            }
            gs_MinZ = mn;
            gs_MaxZ = mx;
        }
        GroupMemoryBarrierWithGroupSync();

        // 2. Skip culling completely on sky-only tiles; build 32-bit 2.5D mask only on depth discontinuities
        float tileMinZ = gs_MinZ;
        float tileMaxZ = gs_MaxZ;
        if (tileMinZ < cb0_NearFar.y - 1.0f) {
            float zSpan = tileMaxZ - tileMinZ;
            bool use25D = (zSpan > 32.0f);
            float invSpan = use25D ? (32.0f / zSpan) : 0.0f;

            if (use25D) {
                uint bin = min((uint)((clampedZ - tileMinZ) * invSpan), 31u);
                InterlockedOr(gs_DepthMask, 1u << bin);
                GroupMemoryBarrierWithGroupSync();
            }

            // 3. Cooperative 64-thread light culling (2.5D Z-mask + 4 tile frustum planes)
            uint depthMask = use25D ? gs_DepthMask : 0xFFFFFFFFu;
            float4 pXZ = gs_PlanesXZ;
            float4 pYZ = gs_PlanesYZ;
            for (uint i = flatID; i < numLights; i += 64u) {
                LightRecord lr = tLights[i];
                float r = lr.radius;
#if VR
                float3 lpos = (tileEye == 0u) ? lr.pos0 : lr.pos1;
#else
                float3 lpos = lr.pos;
#endif
                float lz = lpos.z;
                if (lz + r < tileMinZ || lz - r > tileMaxZ) continue;

                if (use25D) {
                    int lo = clamp((int)floor((lz - r - tileMinZ) * invSpan), 0, 31);
                    int hi = clamp((int)floor((lz + r - tileMinZ) * invSpan), 0, 31);
                    uint lightMask = (0xFFFFFFFFu >> (31u - (uint)(hi - lo))) << (uint)lo;
                    if ((depthMask & lightMask) == 0u) continue;
                }

                if (dot(pXZ.xy, lpos.xz) < -r) continue;
                if (dot(pXZ.zw, lpos.xz) < -r) continue;
                if (dot(pYZ.xy, lpos.yz) < -r) continue;
                if (dot(pYZ.zw, lpos.yz) < -r) continue;

                uint slot;
                InterlockedAdd(gs_LightCount, 1u, slot);
                if (slot < 127u) gs_LightIndices[slot] = i;
            }
            GroupMemoryBarrierWithGroupSync();
        }
    } else if (flatID == 0u) {
        gs_LightCount = 0u;
    }

    if (numLights == 0u) GroupMemoryBarrierWithGroupSync();

    // 5. Shade pixel
    uint tileCount = min(gs_LightCount, 127u);
    float diffScale = cb0_Counts.y * 0.333333f;

    float3 diffAccum = float3(0.0f, 0.0f, 0.0f);
    float3 specAccum = float3(0.0f, 0.0f, 0.0f);

#if !AMBIENT
    if (tileCount == 0u) {
        uDiffuse[px] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        uSpecular[px] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
#endif

    // Decode GBuffer normal, view dir, material
    float2 encN = tNormal.Load(int3(px, 0)).xy * 4.0f - 2.0f;
    float fN = dot(encN, encN);
    float gN = sqrt(1.0f - fN * 0.25f);
    float3 N = float3(encN * gN, -(1.0f - fN * 0.5f));

    float invViewLen = rsqrt(dot(viewPos, viewPos));
    float3 V = -viewPos * invViewLen;
    float4 g4 = tMaterial.Load(int3(px, 0));
    bool isHair = abs(g4.w * 255.0f - 1.0f) < 0.25f;
    float NdotV = dot(N, V);
    float NdotV_sat = saturate(NdotV);

#if AMBIENT
    float ambSpecMask = isHair ? 0.0f : g4.y;
    float4 N4 = float4(N, 1.0f);
    float3 ambD = float3(dot(cb0_Ambient0, N4), dot(cb0_Ambient1, N4), dot(cb0_Ambient2, N4));
    diffAccum = exp2(log2(ambD) * 2.2f);
    float3 R = (2.0f * NdotV) * N - V;
    float4 R4 = float4(R, 1.0f);
    float3 ambS = float3(dot(cb0_Ambient0, R4), dot(cb0_Ambient1, R4), dot(cb0_Ambient2, R4));
    ambS = exp2(log2(ambS) * 2.2f);
    float ambFres = exp2(log2(1.0f - NdotV_sat) * (3.0f - g4.x)) * 0.25f;
    specAccum = ambSpecMask * (ambFres * ambS);
#endif

    if (tileCount > 0u) {
        float roughness = 1.0f - g4.x;
        float specMask = (
#if AMBIENT
            ambSpecMask
#else
            g4.y
#endif
        ) * 3.141593f;
        float specPow = exp2(g4.x * 10.0f + 1.0f);
        float specNorm = (specPow + 2.0f) * 0.159155f;
        float invNdotV = 1.0f / NdotV_sat;
        float rimFres = exp2(log2(1.0f - NdotV_sat) * 0.01f);

        [branch]
        if (!isHair) {
            // Non-hair fast path (99.5% of pixels): zero t1 (GBuf1) reads, zero hair trig, hoisted Oren-Nayar A/B
            float sinVsq = 1.0f - NdotV * NdotV;
            float r2 = roughness * roughness;
            float orenA = 1.0f - 0.5f * (r2 / (r2 + 0.57f));
            float orenB = 0.45f * (r2 / (r2 + 0.09f));
            bool hasSpecMat = (specMask > 0.0f);

            [loop]
            for (uint li = 0u; li < tileCount; ++li) {
                LightRecord lr = tLights[gs_LightIndices[li]];
#if VR
                float3 toLight = ((eye == 0u) ? lr.pos0 : lr.pos1) - viewPos;
#else
                float3 toLight = lr.pos - viewPos;
#endif
                float distSq = dot(toLight, toLight);
                float r = lr.radius;

                // Fast exact range reject (skips sqrt/rsqrt/pow and all 120 PBR instructions)
                if (distSq >= r * r && (lr.falloff.x + lr.falloff.y) >= 1.0f) continue;

                // Fast exact backface reject BEFORE rsqrt/attenuation pow
                float NdotToL = dot(N, toLight);
                bool isAmbLight = (lr.flags & 8u) != 0u;
                if (!isAmbLight && NdotToL <= 0.0f) continue;

                float invDist = rsqrt(distSq);
                float dist = distSq * invDist;
                float attenRaw = EvalAttenRaw(dist, r, lr.falloff);
                if (attenRaw <= 0.0f) continue;

                float atten = exp2(log2(attenRaw) * 2.2f);

                if (isAmbLight) {
                    diffAccum += lr.color * atten;
                    continue;
                }

                float3 L = toLight * invDist;
                float NdotL = NdotToL * invDist;
                float NdotL_sat = min(NdotL, 1.0f);
                float VdotL = dot(V, L);

                float diffFactor;
                if (((lr.flags & 2u) == 0u) && (roughness != 0.0f)) {
                    float cosPhi = max(VdotL - NdotV * NdotL, 0.0f);
                    float sinAlphaSinBeta = sqrt(saturate(sinVsq * (1.0f - NdotL * NdotL)));
                    float tanFactor = sinAlphaSinBeta / max(NdotV, NdotL);
                    diffFactor = (orenA + orenB * cosPhi * tanFactor) * NdotL;
                } else {
                    diffFactor = NdotL_sat;
                }
                float3 diffTerm = lr.color * diffFactor;

                if ((lr.flags & 4u) == 0u) {
                    float rim = saturate(-VdotL) * rimFres * NdotL_sat * roughness;
                    diffTerm += lr.color * rim;
                }
                diffAccum += diffTerm * atten;

                if (((lr.flags & 16u) != 0u) && hasSpecMat) {
                    float3 H = normalize(V + L);
                    float VdotH = saturate(dot(V, H));
                    float NdotH = saturate(dot(N, H));
                    float D = specNorm * exp2(specPow * log2(NdotH));
                    float minNdot = min(NdotV_sat, NdotL_sat);
                    float gNum = 2.0f * NdotH * minNdot;
                    float gRatio = (NdotV_sat == minNdot) ? 1.0f : (NdotL_sat / NdotV_sat);
                    float G = (VdotH >= gNum) ? ((2.0f * NdotH * gRatio) / VdotH) : invNdotV;
                    float om = 1.0f - VdotH;
                    float om2 = om * om;
                    float om4 = om2 * om2;
                    float om5 = om * om4;
                    float F = min((1.0f - om5) * 0.2f + om5, 1.0f);
                    float specVal = min(G * F * D * 0.25f, 15.0f) * specMask;
                    specAccum += (NdotL_sat * specVal * atten) * lr.color;
                }
            }
        } else {
            // Hair path (~0.5% of pixels)
            float hairClamp = tGBuf1.Load(int3(px, 0)).w;
            float TdotV = dot(g4.xyz, V);
            float sinTV = sqrt(1.0f - min(TdotV * TdotV, 1.0f));
            float2 hairSin, hairCos;
            sincos(cb12_HairShift.yx, hairSin, hairCos);

            [loop]
            for (uint li = 0u; li < tileCount; ++li) {
                LightRecord lr = tLights[gs_LightIndices[li]];
#if VR
                float3 toLight = ((eye == 0u) ? lr.pos0 : lr.pos1) - viewPos;
#else
                float3 toLight = lr.pos - viewPos;
#endif
                float distSq = dot(toLight, toLight);
                float r = lr.radius;

                if (distSq >= r * r && (lr.falloff.x + lr.falloff.y) >= 1.0f) continue;

                float invDist = rsqrt(distSq);
                float dist = distSq * invDist;
                float attenRaw = EvalAttenRaw(dist, r, lr.falloff);
                if (attenRaw <= 0.0f) continue;

                float atten = exp2(log2(attenRaw) * 2.2f);
                if ((lr.flags & 8u) != 0u) {
                    diffAccum += lr.color * atten;
                    continue;
                }

                float3 L = toLight * invDist;
                float NdotL = dot(N, L);
                float NdotL_pos = max(NdotL, 0.0f);
                float NdotL_sat = min(NdotL_pos, 1.0f);

                float TdotL = dot(g4.xyz, L);
                float sinTL = sqrt(1.0f - min(TdotL * TdotL, 1.0f));
                float tDiff = -TdotL * hairCos.x - hairSin.x * sinTL;
                float cosDiff = max(tDiff * TdotV + sinTV * sqrt(1.0f - tDiff * tDiff), 0.0f);
                float hDiff = min(hairClamp, saturate(cb12_HairParams.z * exp2(log2(cosDiff) * cb12_HairParams.w) + NdotL_pos));
                float3 diffTerm = lr.color * hDiff;

                if ((lr.flags & 4u) == 0u) {
                    float rim = saturate(dot(V, -L)) * rimFres * NdotL_sat * roughness;
                    diffTerm += lr.color * rim;
                }
                diffAccum += diffTerm * atten;

                if ((lr.flags & 16u) != 0u) {
                    float tSpec = -TdotL * hairCos.y - hairSin.y * sinTL;
                    float cosSpec = max(tSpec * TdotV + sinTV * sqrt(1.0f - tSpec * tSpec), 0.0f);
                    float hSpec = cb12_HairParams.x * exp2(log2(cosSpec) * cb12_HairParams.y);
                    specAccum += (NdotL_sat * hSpec * atten) * lr.color;
                }
            }
        }
    }

    uDiffuse[px] = float4(diffScale * diffAccum, 0.0f);
    uSpecular[px] = float4(specAccum, 0.0f);
}
