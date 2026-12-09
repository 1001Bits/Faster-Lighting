// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Volumetric lighting's volume, one froxel per thread, with the same operations in the same order as the game's own
// generate step (SE 1.5.97), so each froxel gets the same bits; checked against the game's shader before any use. No
// "precise": the game's shader lets the driver fuse and reorder its arithmetic, and ours must give it the same freedom.
// LIMIT: a column stops at its last slice the apply step can read (Limit: slices needed from the front, per column).
// COPY: the copy volume gets the density too, as the game's step does.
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
#if COPY
RWTexture3D<float4> Copy : register(u1);
#endif
#if LIMIT
Texture2D<uint> Limit : register(t4);
#endif

static const float3 Jitter[8] = { float3(0, 0, 0), float3(0, 0, 1), float3(0, 1, 0), float3(0, 1, 1),
                                  float3(1, 0, 0), float3(1, 0, 1), float3(1, 1, 0), float3(1, 1, 1) };

[numthreads(32, 32, 1)] void main(uint3 id : SV_DispatchThreadID)
{
#if LIMIT
	if (id.z >= Limit.Load(int3(id.xy, 0)))
		return;
#endif
	float3 uvw = (float3)id / c[20].xyz;
	uvw = mad(Jitter[(uint)c[22].w], asfloat(0x3a83126f).xxx, uvw);
	float4 clip;
	clip.z = Table.SampleLevel(TableSampler, uvw.z, 0).x;
	float flipped = 1.0f - uvw.y;
	clip.xy = mad(float2(uvw.x, flipped), 2.0f.xx, -1.0f.xx);
	clip.w = 1.0f;
	float4 world = float4(dot(c[4], clip), dot(c[5], clip), dot(c[6], clip), dot(c[7], clip));
	world = world / world.wwww;
	float viewDepth = dot(c[2], world) / dot(c[3], world);

	float lit;
	if (c[17].z >= viewDepth) {
		const bool three = asfloat(0x40200000) < c[17].w;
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
		if (c[18].x < 0.5f) {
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
	float r = rsqrt(dot(-world.xyz, -world.xyz));
	float3 view = -world.xyz * r.xxx;
	float q = rsqrt(dot(c[19].xyz, c[19].xyz));
	float3 sun = q.xxx * c[19].xyz;
	float cosine = dot(view, sun);
	float numerator = mad(-c[23].y, c[23].y, 1.0f);
	float denominator = mad(c[23].y, -cosine, 1.0f);
	denominator = denominator * asfloat(0x41490fda);
	float phase = numerator / denominator;
	phase = phase + -1.0f;
	phase = mad(c[23].x, phase, 1.0f);
	float shaded = noise * lit;
	float density = phase * shaded;
	Density[id] = density.xxxx;
#if COPY
	Copy[id] = density.xxxx;
#endif
}
