// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Compares the game's summed volumes with ours (both volumes, as our sum leaves them), bit for bit, and counts the cells that
// differ.
Texture3D<float> Expected : register(t0);      // our accumulation volume
Texture3D<float> Accumulation : register(t1);  // the game's
Texture3D<float> Copy : register(t2);          // the game's copy volume
Texture3D<float> ExpectedCopy : register(t3);  // our copy volume
RWByteAddressBuffer Differ : register(u0);     // [0] accumulation cells, [4] copy cells

cbuffer Shape : register(b0)
{
	uint2 Covered;
	uint Depth;
	uint OddDepth;
};

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Covered.x || id.y >= Covered.y || id.z >= Depth)
		return;
	uint previous;
	if (asuint(Accumulation.Load(int4(id, 0))) != asuint(Expected.Load(int4(id, 0))))
		Differ.InterlockedAdd(0, 1, previous);
	if (asuint(Copy.Load(int4(id, 0))) != asuint(ExpectedCopy.Load(int4(id, 0))))
		Differ.InterlockedAdd(4, 1, previous);
}
