// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Reduces the main depth buffer into a coarse min/max depth tile grid for conservative light occlusion culling.
// Sky pixels (at farDepth) ARE included in the farthest depth so a mixed sky+geometry tile never falsely occludes a light.
Texture2D<float> depthMap : register(t0);
RWTexture2D<float2> tiles : register(u0);

cbuffer Params : register(b0)
{
	uint2 size;
	uint tileSize;
	float farDepth;
};

groupshared uint nearest;
groupshared uint deepest;

[numthreads(16, 16, 1)] void main(uint3 groupId : SV_GroupID, uint3 laneId : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
	if (lane == 0) {
		nearest = 0x7F800000;
		deepest = 0;
	}
	GroupMemoryBarrierWithGroupSync();
	const uint2 begin = groupId.xy * tileSize;
	const uint2 end = min(begin + tileSize, size);
	uint lo = 0x7F800000;
	uint hi = 0;
	for (uint y = begin.y + laneId.y; y < end.y; y += 16) {
		for (uint x = begin.x + laneId.x; x < end.x; x += 16) {
			const float d = depthMap.Load(int3(x, y, 0));
			const uint bits = asuint(saturate(d)) & 0x7FFFFFFF;
			lo = min(lo, bits);
			hi = max(hi, bits);
		}
	}
	InterlockedMin(nearest, lo);
	InterlockedMax(deepest, hi);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0)
		tiles[groupId.xy] = nearest == 0x7F800000 ? float2(farDepth, farDepth) : float2(asfloat(nearest), asfloat(deepest));
}
