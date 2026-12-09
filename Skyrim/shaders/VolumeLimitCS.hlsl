// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Each volume column's slice count from the front that the apply step can read: the deepest table coordinate over the column
// and its eight neighbours (a pixel's filtered sample also reads the next column), the two slices the filtered sample reads,
// and one more slice of margin. The volume is then built and summed only that far.
cbuffer Shape : register(b0)
{
	uint2 Pixels;
	uint2 Columns;
	uint Slices;
	uint3 Unused;
};

ByteAddressBuffer Deepest : register(t0);  // per column: the largest table coordinate of its own pixels (FroxelDepthCS, PASS 0)
RWTexture2D<uint> Limit : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Columns.x || id.y >= Columns.y)
		return;
	float deepest = 0.0f;
	for (int dy = -1; dy <= 1; ++dy)
		for (int dx = -1; dx <= 1; ++dx) {
			const int2 c = clamp((int2)id.xy + int2(dx, dy), int2(0, 0), (int2)Columns - 1);
			deepest = max(deepest, asfloat(Deepest.Load(4 * (c.y * Columns.x + c.x))));
		}
	// The filtered sample at coordinate w reads slices floor(w * Slices - 0.5) and the one after: that many plus one, plus one.
	Limit[id.xy] = (uint)clamp((int)floor(deepest * Slices - 0.5f) + 3, 1, (int)Slices);
}
