// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Census / SkipUnseen depth reduction: how deep into the volumetric-lighting volume the scene reaches.
// PASS 0, one thread per volume column: computes the maximum scene depth over the pixels falling in this column
// (using 2x2 GatherRed for interior quads) and samples the monotonic depth-to-slice table ONCE per column.
// PASS 1, one thread per column: 3x3 dilation across neighbouring columns (trilinear filtering reads neighbours),
// converted into slice counts and reduced per group.
cbuffer Shape : register(b0)
{
	uint2 Pixels;   // the drawn depth area (with dynamic resolution applied)
	uint2 Columns;  // the volume's width and height
	uint Slices;
	uint3 Unused;
};

#ifndef CHECK
#	define CHECK 0
#endif

#if PASS == 0
Texture2D<float> Depth : register(t0);
Texture1D<float> Table : register(t1);
SamplerState Clamped : register(s0);
RWByteAddressBuffer Deepest : register(u0);  // per column: the largest table coordinate (bits of a non-negative float)

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Columns.x || id.y >= Columns.y)
		return;
	const float2 scale = (float2)Pixels / (float2)Columns;
	const uint2 from = (uint2)max(ceil(id.xy * scale - 0.5f), 0.0f);
	const uint2 to = uint2(id.x + 1 == Columns.x ? Pixels.x : min((uint)max(ceil((id.x + 1) * scale - 0.5f), 0.0f), Pixels.x),
	                       id.y + 1 == Columns.y ? Pixels.y : min((uint)max(ceil((id.y + 1) * scale - 0.5f), 0.0f), Pixels.y));
	uint texW, texH;
	Depth.GetDimensions(texW, texH);
	const float2 invTex = 1.0f / float2(texW, texH);
	float maxDepth = 0.0f;
	uint y = from.y;
	for (; y + 1 < to.y; y += 2) {
		uint x = from.x;
		for (; x + 1 < to.x; x += 2) {
			const float4 d4 = Depth.GatherRed(Clamped, float2(x + 1.0f, y + 1.0f) * invTex);
			maxDepth = max(maxDepth, max(max(d4.x, d4.y), max(d4.z, d4.w)));
		}
		if (x < to.x) {
			maxDepth = max(maxDepth, Depth.Load(int3(x, y, 0)));
			maxDepth = max(maxDepth, Depth.Load(int3(x, y + 1, 0)));
		}
	}
	if (y < to.y) {
		for (uint x = from.x; x < to.x; ++x)
			maxDepth = max(maxDepth, Depth.Load(int3(x, y, 0)));
	}
	// Table (Repartition: depth -> slice coordinate) is monotonically non-decreasing, so sampling once at maxDepth is exact.
	const float deepest = Table.SampleLevel(Clamped, maxDepth, 0);
	Deepest.Store(4 * (id.y * Columns.x + id.x), asuint(min(deepest, 0.9999f)));
}
#else
ByteAddressBuffer Deepest : register(t0);
#if CHECK
Texture2D<uint> Built : register(t1);  // [Volumetric] SkipUnseen: each column's slices built this frame
#endif
RWByteAddressBuffer Totals : register(u0);  // [0] slices needed, summed; [4] columns; [8] columns needing every slice;
                                            // [12], [16], [20] columns needing at most a quarter, half, three quarters;
                                            // [24] (CHECK) columns needing more slices than were built
groupshared uint need, columns, full, quarter, halfway, threeQuarters, beyond;

[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
	if (index == 0) {
		need = 0;
		columns = 0;
		full = 0;
		quarter = 0;
		halfway = 0;
		threeQuarters = 0;
		beyond = 0;
	}
	GroupMemoryBarrierWithGroupSync();
	if (id.x < Columns.x * Columns.y) {
		const int2 at = int2(id.x % Columns.x, id.x / Columns.x);
		float deepest = 0.0f;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx) {
				const int2 c = clamp(at + int2(dx, dy), int2(0, 0), (int2)Columns - 1);
				deepest = max(deepest, asfloat(Deepest.Load(4 * (c.y * Columns.x + c.x))));
			}
		// The filtered sample at coordinate w reads slices floor(w * Slices - 0.5) and the one after.
		const uint slices = (uint)clamp((int)floor(deepest * Slices - 0.5f) + 2, 1, (int)Slices);
		uint previous;
		InterlockedAdd(need, slices, previous);
		InterlockedAdd(columns, 1, previous);
		if (slices >= Slices)
			InterlockedAdd(full, 1, previous);
		if (4 * slices <= Slices)
			InterlockedAdd(quarter, 1, previous);
		if (2 * slices <= Slices)
			InterlockedAdd(halfway, 1, previous);
		if (4 * slices <= 3 * Slices)
			InterlockedAdd(threeQuarters, 1, previous);
#if CHECK
		if (slices > Built.Load(int3(at, 0)))
			InterlockedAdd(beyond, 1, previous);
#endif
	}
	GroupMemoryBarrierWithGroupSync();
	if (index == 0) {
		uint previous;
		Totals.InterlockedAdd(0, need, previous);
		Totals.InterlockedAdd(4, columns, previous);
		Totals.InterlockedAdd(8, full, previous);
		Totals.InterlockedAdd(12, quarter, previous);
		Totals.InterlockedAdd(16, halfway, previous);
		Totals.InterlockedAdd(20, threeQuarters, previous);
		Totals.InterlockedAdd(24, beyond, previous);
	}
}
#endif
