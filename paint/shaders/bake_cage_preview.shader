
cbuffer constants {
	float4x4 W;
	float4x4 N;
	float4x4 VP;
	float4 params; // x: ray_offset, y: use_offset_map, z: cage_opacity, w: unused
	float4 eye;    // xyz: camera world position
};

sampler sampler_linear;
tex2d offset_map;

struct vert_in {
	float4 pos;
	float2 nor;
	float2 tex;
};

struct vert_out {
	float4 pos;
	float3 wpos;
	float3 wnor;
	float3 bary;
};

vert_out vert(vert_in input) {
	vert_out output;
	float4 wp   = constants.W * float4(input.pos.xyz, 1.0);
	float3 nloc = float3(input.nor.xy, input.pos.w);
	float3 wn   = normalize((constants.N * float4(nloc, 0.0)).xyz);
	float  off  = constants.params.x;
	if (constants.params.y > 0.5) {
		float ov = clamp(sample_lod(offset_map, sampler_linear, input.tex, 0.0).r, 0.0, 1.0);
		if (abs(ov - 0.50196) >= 0.003) {
			if (ov < 0.50196) {
				float t = clamp(ov / 0.50196, 0.0, 1.0);
				off     = max(lerp(off * 0.15, off, t), 0.0002);
			}
			else {
				float t = clamp((ov - 0.50196) / (1.0 - 0.50196), 0.0, 1.0);
				off     = max(lerp(off, off * 2.5, t), 0.0002);
			}
		}
	}
	float3 cpos = wp.xyz + wn * off;
	output.pos  = constants.VP * float4(cpos, 1.0);
	output.wpos = cpos;
	output.wnor = wn;

	uint vid    = uint(vertex_id());
	uint corner = vid - (vid / uint(3)) * uint(3);
	if (corner == uint(0)) {
		output.bary = float3(1.0, 0.0, 0.0);
	}
	else if (corner == uint(1)) {
		output.bary = float3(0.0, 1.0, 0.0);
	}
	else {
		output.bary = float3(0.0, 0.0, 1.0);
	}
	return output;
}

float4 frag(vert_out input) {
	float3 V    = normalize(constants.eye.xyz - input.wpos);
	float3 N    = normalize(input.wnor);
	float  ndv  = abs(dot(N, V));
	float  fres = 1.0 - ndv;

	float ex   = smoothstep(0.0, max(abs(ddx(input.bary.x)) + abs(ddy(input.bary.x)), 0.0001) * 1.15, input.bary.x);
	float ey   = smoothstep(0.0, max(abs(ddx(input.bary.y)) + abs(ddy(input.bary.y)), 0.0001) * 1.15, input.bary.y);
	float ez   = smoothstep(0.0, max(abs(ddx(input.bary.z)) + abs(ddy(input.bary.z)), 0.0001) * 1.15, input.bary.z);
	float edge = 1.0 - min(ex, min(ey, ez));

	float  fill_a   = constants.params.z * (0.12 + 0.38 * fres * fres);
	float  wire_a   = clamp(constants.params.z * 1.6, 0.15, 0.85) * edge;
	float  a        = max(fill_a, wire_a);
	float3 fill_col = float3(0.15, 0.82, 0.42) * (0.65 + 0.35 * ndv);
	float3 wire_col = float3(0.28, 0.96, 0.52);
	float3 col      = lerp(fill_col, wire_col, edge);
	return float4(col, a);
}
