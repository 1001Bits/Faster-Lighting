// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Volumetric lighting's front-to-back sum in one dispatch. Each thread walks one column of the volume and adds its slices in
// order, the same additions the game makes with one dispatch per slice. A half-float volume rounds every stored sum, so the
// HALF build rounds the running sum the same way before the next addition.
// INPLACE: reads density from the accumulation volume UAV itself.
// WRITE_COPY: also writes the ping-pong copy volume (needed only for check-mode parity; nothing in the game reads Copy's SRV).
// LIMIT: each column stops at its own slice count (Limits), the slices the apply step can read; the rest are left as they are.
#ifndef HALF
#	define HALF 0
#endif
#ifndef INPLACE
#	define INPLACE 0
#endif
#ifndef LIMIT
#	define LIMIT 0
#endif
#ifndef WRITE_COPY
#	define WRITE_COPY 1
#endif

#if INPLACE
RWTexture3D<float> Sums : register(u0);  // the accumulation volume: density in, sums out
#	if WRITE_COPY
RWTexture3D<float> Copy : register(u1);  // the copy volume: sums out (check mode)
#	endif
#else
Texture3D<float> Density : register(t0);
RWTexture3D<float> Sums : register(u0);
#endif

cbuffer Shape : register(b0)
{
	uint2 Covered;  // the columns the game's dispatches cover (whole 32 x 32 groups)
	uint Depth;     // slices
	uint OddDepth;
};
#if LIMIT
Texture2D<uint> Limits : register(t1);
#endif

float Density3(uint3 at)
{
#if INPLACE
	return Sums[at];
#else
	return Density.Load(int4(at, 0));
#endif
}

void Store(uint3 at, float sum)
{
	Sums[at] = sum;
#if INPLACE && WRITE_COPY
	if (at.z + OddDepth < Depth)
		Copy[at] = sum;
#endif
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Covered.x || id.y >= Covered.y)
		return;
#if LIMIT
	const uint count = min(Depth, Limits.Load(int3(id.xy, 0)));
	if (count == 0)
		return;
#else
	const uint count = Depth;
#endif
	precise float sum = Density3(uint3(id.xy, 0));
#if INPLACE
#	if WRITE_COPY
	if (OddDepth < Depth)
		Copy[uint3(id.xy, 0)] = sum;
#	endif
#else
	Store(uint3(id.xy, 0), sum);
#endif
	// Eight slices are loaded before they are added (and before any of them is overwritten), so their loads overlap; the
	// additions keep their order.
	for (uint z = 1; z < count; z += 8) {
		float slice[8];
		[unroll] for (uint j = 0; j < 8; ++j)
			slice[j] = z + j < count ? Density3(uint3(id.xy, z + j)) : 0.0f;
		[unroll] for (uint k = 0; k < 8; ++k) {
			if (z + k < count) {
				sum = sum + slice[k];
#if HALF
				sum = f16tof32(f32tof16(sum));
#endif
				Store(uint3(id.xy, z + k), sum);
			}
		}
	}
}
