
cbuffer constants {
	float4x4 W;
	float4x4 N;
	float4   tile_uv;
};

sampler sampler_linear;
tex2d world_nor_tex;

struct vert_in {
	float4 pos;
	float2 nor;
	float2 tex;
};

struct vert_out {
	float4 pos;
	float3 wpos;
	float3 wnor;
	float2 uv;
	float2 luv;
};

vert_out vert(vert_in input) {
	vert_out output;
	float4 wp   = constants.W * float4(input.pos.xyz, 1.0);
	output.wpos = wp.xyz;
	float3 nloc = float3(input.nor.xy, input.pos.w);
	float4 wn   = constants.N * float4(nloc, 0.0);
	output.wnor = normalize(wn.xyz);
	output.uv   = input.tex;
	float2 luv  = input.tex * constants.tile_uv.xy + constants.tile_uv.zw;
	output.luv  = luv;
	float2 tpos = float2(luv.x * 2.0 - 1.0, (1.0 - luv.y) * 2.0 - 1.0);
	output.pos  = float4(tpos, 0.0, 1.0);
	return output;
}

float4 frag(vert_out input) {
	float3 n    = normalize(input.wnor);
	float3 n0   = sample_lod(world_nor_tex, sampler_linear, input.luv, 0.0).rgb * float3(2.0, 2.0, 2.0) - float3(1.0, 1.0, 1.0);
	float3 dp1  = ddx(input.wpos);
	float3 dp2  = ddy(input.wpos);
	float2 duv1 = ddx(input.uv);
	float2 duv2 = ddy(input.uv);
	float  u1   = duv1.x;
	float  v1   = duv1.y;
	float  u2   = duv2.x;
	float  v2   = duv2.y;
	float  s    = 1.0;
	if (u1 * v2 - u2 * v1 < 0.0) {
		s = -1.0;
	}
	float3 tu  = (dp1 * v2 - dp2 * v1) * s;
	float3 tv  = (dp2 * u1 - dp1 * u2) * s;
	float3 t   = tu - n * dot(n, tu);
	float3 res = float3(0.5, 0.5, 1.0);
	if (dot(t, t) > dot(tu, tu) * 0.000001) {
		t = normalize(t);
		float3 b = tv - n * dot(n, tv) - t * dot(t, tv);
		if (dot(b, b) > dot(tv, tv) * 0.000001) {
			b = normalize(b);
			float nz = max(dot(n0, n), 0.05);
			res = normalize(float3(dot(n0, t), 0.0 - dot(n0, b), nz)) * float3(0.5, 0.5, 0.5) + float3(0.5, 0.5, 0.5);
		}
	}
	return float4(res, 1.0);
}
