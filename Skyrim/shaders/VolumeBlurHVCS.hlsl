// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Fused 2D groupshared volumetric lighting bilateral blur (H + V in one pass).
// Reproduces vanilla ISVolumetricLightingBlurHCS (cs_0400c956, 990x1x1) followed by ISVolumetricLightingBlurVCS
// (cs_0400cf5e, 1x570x1) with identical 5-tap weights (stride +-6, +-12) and depth-Laplacian edge test (<= 0.002),
// eliminating both the vertical pass's uncoalesced 1x570 memory accesses and the intermediate depth/temp round-trips.
#ifndef TILE_W
#	define TILE_W 32
#endif
#ifndef TILE_H
#	define TILE_H 16
#endif

#define APRON 12
#define LOAD_W (TILE_W + 2 * APRON)
#define LOAD_H (TILE_H + 2 * APRON)

Texture2D<float4> Input : register(t0);
Texture2D<float4> Depth : register(t1);
SamplerState InputSampler : register(s0);
SamplerState DepthSampler : register(s1);
RWTexture2D<float4> Output : register(u0);

cbuffer Params : register(b0)
{
	float2 InvSize;
	float2 Unused0;
	float2 MaxUV;
	uint2 OutputSize;
};

groupshared float sVal[LOAD_H][LOAD_W];
groupshared float sDep[LOAD_H][LOAD_W];

[numthreads(TILE_W, 8, 1)] void main(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID, uint flat : SV_GroupIndex)
{
	const int2 tileOrigin = int2(groupId.x * TILE_W, groupId.y * TILE_H);
	const int2 loadOrigin = tileOrigin - int2(APRON, APRON);

	// 1. Coalesced 2D tile load of Input and Depth into groupshared memory (256 threads loading LOAD_W x LOAD_H).
	const uint totalLoad = LOAD_W * LOAD_H;
	for (uint idx = flat; idx < totalLoad; idx += TILE_W * 8) {
		const uint ly = idx / LOAD_W;
		const uint lx = idx - ly * LOAD_W;
		const int2 px = loadOrigin + int2(lx, ly);
		const float2 uv = min((float2(px) + 0.5f) * InvSize, MaxUV);
		sVal[ly][lx] = Input.SampleLevel(InputSampler, uv, 0).x;
		sDep[ly][lx] = Depth.SampleLevel(DepthSampler, uv, 0).x;
	}
	GroupMemoryBarrierWithGroupSync();

	// 2. Horizontal 5-tap depth-aware blur across the full LOAD_H x TILE_W vertical strip (stored into registers first).
	// Each thread processes ceil(LOAD_H / 8) rows at column x = localId.x.
	const uint gx = localId.x + APRON;
	const uint rowsPerThread = (LOAD_H + 7) / 8;
	float hOut[8];  // LOAD_H <= 64 -> rowsPerThread <= 8
	[unroll] for (uint r = 0; r < rowsPerThread; ++r) {
		const uint ly = localId.y + r * 8;
		if (ly < LOAD_H) {
			const float d0 = sDep[ly][gx];
			const float dm12 = sDep[ly][gx - 12];
			const float dm6 = sDep[ly][gx - 6];
			const float dp6 = sDep[ly][gx + 6];
			const float dp12 = sDep[ly][gx + 12];
			float lap = mad(d0, 5.0f, -dm12);
			lap = lap - dm6;
			lap = lap - d0;
			lap = lap - dp6;
			lap = lap - dp12;
			float v = sVal[ly][gx];
			if (!(0.002f < abs(lap))) {
				const float vm12 = sVal[ly][gx - 12];
				const float vm6 = sVal[ly][gx - 6];
				const float vp6 = sVal[ly][gx + 6];
				const float vp12 = sVal[ly][gx + 12];
				float acc = vm6 * 0.210431f;
				acc = mad(vm12, 0.178400f, acc);
				acc = mad(v, 0.222338f, acc);
				acc = mad(vp6, 0.210431f, acc);
				v = mad(vp12, 0.178400f, acc);
			}
			hOut[r] = v;
		}
	}
	GroupMemoryBarrierWithGroupSync();

	// Write H-blurred strip back into sVal (columns [APRON .. APRON + TILE_W - 1]).
	[unroll] for (uint r2 = 0; r2 < rowsPerThread; ++r2) {
		const uint ly = localId.y + r2 * 8;
		if (ly < LOAD_H) {
			sVal[ly][gx] = hOut[r2];
		}
	}
	GroupMemoryBarrierWithGroupSync();

	// 3. Vertical 5-tap depth-aware blur for the TILE_W x TILE_H output tile and coalesced UAV store.
	const uint outRowsPerThread = (TILE_H + 7) / 8;
	[unroll] for (uint r3 = 0; r3 < outRowsPerThread; ++r3) {
		const uint oy = localId.y + r3 * 8;
		if (oy < TILE_H) {
			const uint2 outPx = uint2(tileOrigin.x + localId.x, tileOrigin.y + oy);
			if (outPx.x < OutputSize.x && outPx.y < OutputSize.y) {
				const uint gy = oy + APRON;
				const float d0 = sDep[gy][gx];
				const float dm12 = sDep[gy - 12][gx];
				const float dm6 = sDep[gy - 6][gx];
				const float dp6 = sDep[gy + 6][gx];
				const float dp12 = sDep[gy + 12][gx];
				float lap = mad(d0, 5.0f, -dm12);
				lap = lap - dm6;
				lap = lap - d0;
				lap = lap - dp6;
				lap = lap - dp12;
				float v = sVal[gy][gx];
				if (!(0.002f < abs(lap))) {
					const float vm12 = sVal[gy - 12][gx];
					const float vm6 = sVal[gy - 6][gx];
					const float vp6 = sVal[gy + 6][gx];
					const float vp12 = sVal[gy + 12][gx];
					float acc = vm6 * 0.210431f;
					acc = mad(vm12, 0.178400f, acc);
					acc = mad(v, 0.222338f, acc);
					acc = mad(vp6, 0.210431f, acc);
					v = mad(vp12, 0.178400f, acc);
				}
				Output[outPx] = v.xxxx;
			}
		}
	}
}
