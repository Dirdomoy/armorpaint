
cbuffer constants {
	float4x4 W;
	float4x4 N;
	float4x4 VP;
	float4 params; // x: ray_offset, y: use_skew_map, z: use_offset_map, w: needle_width
	float4 eye;    // xyz: camera world position, w: skew_preview_scale
	float4 extra;  // x: skew_opacity
};

sampler sampler_linear;
tex2d skew_map;
tex2d offset_map;

struct vert_in {
	float4 pos;  // xyz: local sample point, w: side (-1 or +1)
	float4 anor; // xyz: local averaged normal, w: tip factor t (0 or 1)
	float4 fnor; // xyz: local flat normal, w: 0
	float2 tex;  // xy: sample UV
};

struct vert_out {
	float4 pos;
	float4 col;
};

vert_out vert(vert_in input) {
	vert_out output;
	float3 wp     = (constants.W * float4(input.pos.xyz, 1.0)).xyz;
	float3 avg_n  = normalize((constants.N * float4(input.anor.xyz, 0.0)).xyz);
	float3 flat_n = normalize((constants.N * float4(input.fnor.xyz, 0.0)).xyz);

	float sk = 0.0;
	if (constants.params.y > 0.5) {
		sk = clamp(sample_lod(skew_map, sampler_linear, input.tex, 0.0).r, 0.0, 1.0);
	}

	float off = constants.params.x;
	if (constants.params.z > 0.5) {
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
	float len = max(off * constants.eye.w, 0.0015);

	float3 rdir = avg_n * (1.0 - sk) + flat_n * sk;
	float  rlen = length(rdir);
	if (rlen > 0.0001) {
		rdir = rdir / rlen;
	}
	else {
		rdir = avg_n;
	}

	float  t    = input.anor.w;
	float3 p    = wp + rdir * (len * t);
	float3 vdir = constants.eye.xyz - p;
	float3 side = cross(vdir, rdir);
	float  slen = length(side);
	if (slen > 0.00001) {
		side = side / slen;
	}
	else {
		side = float3(1.0, 0.0, 0.0);
	}
	float w = constants.params.w * (1.0 - t * 0.5);
	p       = p + side * (input.pos.w * w);

	float3 green = float3(0.20, 0.92, 0.36);
	float3 red   = float3(1.0, 0.16, 0.24);
	float3 col   = lerp(green, red, sk);
	float  base_a = (1.0 - t) * 0.82 + 0.18;
	float  a      = clamp(base_a * constants.extra.x, 0.0, 1.0);

	output.pos = constants.VP * float4(p, 1.0);
	output.col = float4(col, a);
	return output;
}

float4 frag(vert_out input) {
	return input.col;
}
