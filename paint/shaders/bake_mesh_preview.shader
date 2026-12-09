
cbuffer constants {
	float4x4 WVP;
	float4x4 W;
};

struct vert_in {
	float4 pos;
	float2 nor;
};

struct vert_out {
	float4 pos;
	float3 wnormal;
};

vert_out vert(vert_in input) {
	vert_out output;
	output.pos     = constants.WVP * float4(input.pos.xyz, 1.0);
	float3 n_local = float3(input.nor.xy, input.pos.w);
	float4 n_world = constants.W * float4(n_local, 0.0);
	output.wnormal = normalize(n_world.xyz);
	return output;
}

float4 frag(vert_out input) {
	float3 n    = normalize(input.wnormal);
	float3 l1   = normalize(float3(0.45, -0.75, 0.5));
	float3 l2   = normalize(float3(-0.6, 0.4, 0.3));
	float  nd1  = max(dot(n, l1), 0.0);
	float  nd2  = max(dot(n, l2), 0.0);
	float  hemi = n.z * 0.5 + 0.5;
	float  lit  = 0.14 + 0.62 * nd1 + 0.18 * nd2 + 0.10 * hemi;
	return float4(lit, lit, lit, 1.0);
}
