
cbuffer constants {
	float4x4 W;
	float4x4 N;
};

struct vert_in {
	float4 pos;
	float2 nor;
	float2 tex;
};

struct vert_out {
	float4 pos;
	float3 wpos;
	float3 wnor;
};

vert_out vert(vert_in input) {
	vert_out output;
	float4 wp     = constants.W * float4(input.pos.xyz, 1.0);
	output.wpos   = wp.xyz;
	float3 nloc   = float3(input.nor.xy, input.pos.w);
	float4 wn     = constants.N * float4(nloc, 0.0);
	output.wnor   = normalize(wn.xyz);
	float2 tpos   = float2(input.tex.x * 2.0 - 1.0, (1.0 - input.tex.y) * 2.0 - 1.0);
	output.pos    = float4(tpos, 0.0, 1.0);
	return output;
}

float4[2] frag(vert_out input) {
	float4 output[2];
	output[0] = float4(input.wpos, 1.0);
	output[1] = float4(normalize(input.wnor), 1.0);
	return output;
}
