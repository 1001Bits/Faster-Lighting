// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Fused volumetric lighting Generate + front-to-back Sum in one column-walking compute pass.
// Each thread walks one column (z = 0 .. count - 1), computing each froxel's density with the exact same operations as
// VolumeGenerateCS (SE 1.5.97), rounding to half-float when HALF=1, accumulating the running sum in a register, and writing
// the accumulation volume ONCE (no intermediate density write/readback, no unused Copy volume writes, and per-column early exit).
#ifndef HALF
#	define HALF 1
#endif
#ifndef LIMIT
#	define LIMIT 1
#endif

cbuffer Constants : register(b0)
{
	float4 c[24];
};

SamplerState Shadow0Sampler : register(s0);
SamplerState Shadow1Sampler : register(s1);
SamplerState TableSampler : register(s2);
SamplerState NoiseSampler : register(s3);
Texture2DArray<float4> Shadow0 : register(t0);
Texture2DArray<float4> Shadow1 : register(t1);
Texture1D<float4> Table : register(t2);  // froxel slice -> device depth
Texture3D<float4> Noise : register(t3);
RWTexture3D<float4> Density : register(u0);
#if LIMIT
Texture2D<uint> Limit : register(t4);
#endif

static const float3 Jitter[8] = { float3(0, 0, 0), float3(0, 0, 1), float3(0, 1, 0), float3(0, 1, 1),
                                  float3(1, 0, 0), float3(1, 0, 1), float3(1, 1, 0), float3(1, 1, 1) };

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	const uint depth = (uint)c[20].z;
#if LIMIT
	const uint count = min(depth, Limit.Load(int3(id.xy, 0)));
	if (count == 0)
		return;
#else
	const uint count = depth;
#endif
	// Loop-invariant column setup (same arithmetic as VolumeGenerateCS, hoisted out of the Z loop).
	const float3 jitter = Jitter[(uint)c[22].w];
	const float2 uv = mad(jitter.xy, asfloat(0x3a83126f).xx, (float2)id.xy / c[20].xy);
	const float flipped = 1.0f - uv.y;
	const float2 clipXY = mad(float2(uv.x, flipped), 2.0f.xx, -1.0f.xx);
	const float q = rsqrt(dot(c[19].xyz, c[19].xyz));
	const float3 sun = q.xxx * c[19].xyz;
	const float numerator = mad(-c[23].y, c[23].y, 1.0f);
	const bool three = asfloat(0x40200000) < c[17].w;
	const bool twoShadowMaps = c[18].x < 0.5f;

	precise float runningSum = 0.0f;
	for (uint z = 0; z < count; ++z) {
		const float uvwZ = mad(jitter.z, asfloat(0x3a83126f), (float)z / c[20].z);
		float4 clip;
		clip.xy = clipXY;
		clip.z = Table.SampleLevel(TableSampler, uvwZ, 0).x;
		clip.w = 1.0f;
		float4 world = float4(dot(c[4], clip), dot(c[5], clip), dot(c[6], clip), dot(c[7], clip));
		world = world / world.wwww;
		const float viewDepth = dot(c[2], world) / dot(c[3], world);

		float lit;
		if (c[17].z >= viewDepth) {
			const bool beyond1 = c[17].y < viewDepth;
			const bool beyond0 = c[17].x < viewDepth;
			const bool second = beyond1 && three;
			float4 m0 = beyond0 ? c[11] : c[8];
			float4 m1 = beyond0 ? c[12] : c[9];
			float4 m2 = beyond0 ? c[13] : c[10];
			float2 biasSlice = beyond0 ? float2(0.0f, 1.0f) : float2(asfloat(0x3c23d70a), 0.0f);
			m0 = second ? c[14] : m0;
			m1 = second ? c[15] : m1;
			m2 = second ? c[16] : m2;
			biasSlice = second ? float2(0.0f, 2.0f) : biasSlice;
			const float4 at = float4(world.xyz, 1.0f);
			const float3 s = float3(dot(m0, at), dot(m1, at), dot(m2, at));
			const float d0 = Shadow0.SampleLevel(Shadow0Sampler, float3(s.xy, biasSlice.y), 0).x;
			if (twoShadowMaps) {
				const float d1 = Shadow1.SampleLevel(Shadow1Sampler, float3(s.xy, biasSlice.y), 0).x;
				const float reference = -biasSlice.x + s.z;
				lit = min(d1 >= reference ? 1.0f : 0.0f, d0 >= reference ? 1.0f : 0.0f);
			} else {
				const float reference = -biasSlice.x + s.z;
				lit = d0 >= reference ? 1.0f : 0.0f;
			}
		} else {
			lit = 1.0f;
		}

		float3 n = world.xyz + c[21].xyz;
		n = n * c[21].www;
		n = n * asfloat(0x3c4ccccd).xxx;
		float noise = Noise.SampleLevel(NoiseSampler, n, 0).x;
		float h = saturate(world.z * asfloat(0x3bda740e));
		float t = mad(h, -2.0f, 3.0f);
		h = h * h;
		h = h * t;
		h = mad(h, -0.75f, 1.0f);
		noise = mad(noise, h, -1.0f);
		noise = mad(c[23].z, noise, 1.0f);
		const float r = rsqrt(dot(-world.xyz, -world.xyz));
		const float3 view = -world.xyz * r.xxx;
		const float cosine = dot(view, sun);
		float denominator = mad(c[23].y, -cosine, 1.0f);
		denominator = denominator * asfloat(0x41490fda);
		float phase = numerator / denominator;
		phase = phase + -1.0f;
		phase = mad(c[23].x, phase, 1.0f);
		const float shaded = noise * lit;
		float density = phase * shaded;
#if HALF
		density = f16tof32(f32tof16(density));
#endif
		if (z == 0) {
			runningSum = density;
		} else {
			runningSum = runningSum + density;
#if HALF
			runningSum = f16tof32(f32tof16(runningSum));
#endif
		}
		Density[uint3(id.xy, z)] = runningSum.xxxx;
	}
}
