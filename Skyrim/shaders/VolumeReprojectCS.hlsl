// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
// Temporally reprojects the previous frame's summed volumetric lighting volume into the current camera frustum.
// Used on reused frames when [Volumetric] UpdateEveryNthFrame > 1 to eliminate the 1-frame camera-rotation lag.
Texture3D<float4> PrevVolume : register(t0);
Texture1D<float4> InvRepartition : register(t1);  // slice -> device depth (descriptor +0x80)
Texture1D<float4> Repartition : register(t2);     // device depth -> slice (descriptor +0x78)
SamplerState LinearClamp : register(s0);
RWTexture3D<float4> Output : register(u0);

cbuffer Params : register(b0)
{
	float4 CurrInvVP[4];
	float4 PrevVP[4];
	float4 DeltaPos;  // currPosAdjust - prevPosAdjust (xyz)
	uint4 Dims;       // coveredX, coveredY, depth, 0
};

[numthreads(8, 8, 4)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Dims.x || id.y >= Dims.y || id.z >= Dims.z)
		return;
	const float3 uvw = (float3(id) + 0.5f) / float3(Dims.xyz);
	float4 clip;
	clip.xy = float2(uvw.x * 2.0f - 1.0f, (1.0f - uvw.y) * 2.0f - 1.0f);
	clip.z = InvRepartition.SampleLevel(LinearClamp, uvw.z, 0).x;
	clip.w = 1.0f;

	float4 world = float4(dot(CurrInvVP[0], clip), dot(CurrInvVP[1], clip), dot(CurrInvVP[2], clip), dot(CurrInvVP[3], clip));
	world.xyz /= world.w;

	const float4 prevW = float4(world.xyz + DeltaPos.xyz, 1.0f);
	const float4 prevClip = float4(dot(PrevVP[0], prevW), dot(PrevVP[1], prevW), dot(PrevVP[2], prevW), dot(PrevVP[3], prevW));

	float val;
	if (prevClip.w > 1e-4f) {
		const float3 prevNdc = prevClip.xyz / prevClip.w;
		const float2 prevUV = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
		const float prevZ = Repartition.SampleLevel(LinearClamp, saturate(prevNdc.z), 0).x;
		val = PrevVolume.SampleLevel(LinearClamp, float3(saturate(prevUV), min(prevZ, 0.9999f)), 0).x;
	} else {
		val = PrevVolume.SampleLevel(LinearClamp, uvw, 0).x;
	}
	Output[id] = val.xxxx;
}
