
cbuffer constant_buffer {
	float4 v0; // x: mode (0=NormalWS, 1=Height, 2=ID, 3=Curvature, 5=Pad1px, 6=AO, 7=Bent, 8=Thick, 9=BilateralDenoise, 10=CreaseSmooth), y: ray_offset, z: ray_distance, w: group_index or frame
	float4 v1; // x: ao_strength, y: up_axis, z: curv_strength, w: id_seed_offset
	float4 v2; // x: use_skew_map, y: use_offset_map, z: use_flat_normal, w: unused
	float4 v3; // x: tile_px0, y: tile_py0, z: full_w, w: full_h
	float4 v4;
};

bvh     scene;
tex2d   render_target;
tex2d   mytexture0;
tex2d   mytexture1;
tex2d   mytexture2;
tex2d   mytexture_env;
tex2d   mytexture_sobol;
tex2d   mytexture_scramble;
tex2d   mytexture_rank;
tex2d   mytexture_env_cdf;
sampler sampler_linear;

const float INV_S16    = 0.000030518509476;
const float PI2        = 6.283185307;
const int   AO_SAMPLES = 32;

struct hp_hit {
	bool   hit;
	float3 pos;
	float3 nor;
	float3 gnor;
	float  dist;
	uint   geom;
};

float2 s16_to_f32(uint val) {
	int a = int(val << 16) >> 16;
	int b = int(val) >> 16;
	return float2(float(a), float(b)) * INV_S16;
}

float3 hit_attribute(float3 a0, float3 a1, float3 a2, float2 barycentrics) {
	return a0 + barycentrics.x * (a1 - a0) + barycentrics.y * (a2 - a0);
}

uint2 table_texel(int i) {
	int t = (i & 131071) >> 2;
	return uint2(uint(t & 127), uint(t >> 7));
}

uint table_channel(float4 c, int i) {
	int   ch = i & 3;
	float v  = c.a;
	if (ch == 0) {
		v = c.r;
	}
	else if (ch == 1) {
		v = c.g;
	}
	else if (ch == 2) {
		v = c.b;
	}
	return uint(v * 255.0);
}

float rand(int pixel_i, int pixel_j, int sample_index, int sample_dimension, int frame) {
	int    i              = ((sample_dimension & 255) % 8) + (((pixel_i + frame * 9) & 127) + ((pixel_j + frame * 11) & 127) * 128) * 8;
	float4 scramble       = mytexture_scramble[table_texel(i)];
	uint   scramble_value = table_channel(scramble, i);

	int    r          = (sample_dimension & 255) + (((pixel_i + frame * 9) & 127) + ((pixel_j + frame * 11) & 127) * 128) * 8;
	float4 rank       = mytexture_rank[table_texel(r)];
	uint   rank_value = table_channel(rank, r);

	sample_index               = sample_index & 255;
	sample_dimension           = sample_dimension & 255;
	int    ranked_sample_index = sample_index ^ int(rank_value);
	float4 sobol               = mytexture_sobol[uint2(uint(ranked_sample_index), uint(sample_dimension))];
	int    value               = int(sobol.r * 255.0);
	value                      = value ^ int(scramble_value);
	return (0.5 + float(value)) / 256.0;
}

float3 cos_weighted_hemisphere_direction(uint3 id, float3 n, int sample, int seed, int frame) {
	float f0 = rand(int(id.x), int(id.y), sample, seed, frame);
	float f1 = rand(int(id.x), int(id.y), sample, seed + 1, frame);
	float z  = f0 * 2.0 - 1.0;
	float a  = f1 * PI2;
	float r  = sqrt(max(0.0, 1.0 - z * z));
	float x  = r * cos(a);
	float y  = r * sin(a);
	return normalize(n + float3(x, y, z));
}

hp_hit trace_hp(float3 base_pos, float3 ray_dir, float eff_off, float ray_dist) {
	hp_hit res;
	res.hit  = false;
	res.pos  = base_pos;
	res.nor  = ray_dir;
	res.gnor = ray_dir;
	res.dist = eff_off;
	res.geom = uint(0);

	ray r;
	r.origin    = base_pos + ray_dir * eff_off;
	r.direction = -ray_dir;
	r.min       = 0.0001;
	r.max       = ray_dist + eff_off;

	float total_t = 0.0;
	for (int step = 0; step < 6; step += 1) {
		ray_query q;
		ray_query_trace(q, scene, r);
		if (!ray_query_hit(q)) {
			break;
		}
		float hit_t  = ray_query_distance(q);
		float cand_t = total_t + hit_t;

		float2   bary  = ray_query_barycentrics(q);
		uint4    a0    = ray_query_vertex(q, 0);
		uint4    a1    = ray_query_vertex(q, 1);
		uint4    a2    = ray_query_vertex(q, 2);
		float2   zw0   = s16_to_f32(a0.y);
		float2   zw1   = s16_to_f32(a1.y);
		float2   zw2   = s16_to_f32(a2.y);
		float3   vp0   = float3(s16_to_f32(a0.x), zw0.x);
		float3   vp1   = float3(s16_to_f32(a1.x), zw1.x);
		float3   vp2   = float3(s16_to_f32(a2.x), zw2.x);
		float3   vn0   = float3(s16_to_f32(a0.z), zw0.y);
		float3   vn1   = float3(s16_to_f32(a1.z), zw1.y);
		float3   vn2   = float3(s16_to_f32(a2.z), zw2.y);
		float3   n_obj = hit_attribute(vn0, vn1, vn2, bary);
		float3   ng    = cross(vp1 - vp0, vp2 - vp0);
		if (dot(ng, ng) <= 0.00000000000000000001) {
			ng = n_obj;
		}
		if (dot(ng, n_obj) < 0.0) {
			ng = -ng;
		}
		float3x3 o2w  = ray_query_object_to_world(q);
		float3   n    = normalize(o2w * n_obj);
		float3   ng_w = normalize(o2w * ng);

		if (dot(ng_w, ray_dir) > 0.001) {
			res.hit  = true;
			res.pos  = r.origin + r.direction * hit_t;
			res.nor  = n;
			res.gnor = ng_w;
			res.dist = cand_t;
			res.geom = ray_query_geometry(q);
			break;
		}

		float adv = hit_t + 0.0002;
		total_t += adv;
		r.origin = r.origin + r.direction * adv;
		r.max    = r.max - adv;
		if (r.max <= 0.0002) {
			break;
		}
	}
	if (!res.hit) {
		ray ro;
		ro.origin    = base_pos - ray_dir * 0.0002;
		ro.direction = ray_dir;
		ro.min       = 0.0001;
		ro.max       = max(eff_off * 4.0, 0.015);
		for (int ostep = 0; ostep < 3; ostep += 1) {
			ray_query qo;
			ray_query_trace(qo, scene, ro);
			if (!ray_query_hit(qo)) {
				break;
			}
			float  ohit_t = ray_query_distance(qo);
			float2 obary  = ray_query_barycentrics(qo);
			uint4  oa0    = ray_query_vertex(qo, 0);
			uint4  oa1    = ray_query_vertex(qo, 1);
			uint4  oa2    = ray_query_vertex(qo, 2);
			float2 ozw0   = s16_to_f32(oa0.y);
			float2 ozw1   = s16_to_f32(oa1.y);
			float2 ozw2   = s16_to_f32(oa2.y);
			float3 ovp0   = float3(s16_to_f32(oa0.x), ozw0.x);
			float3 ovp1   = float3(s16_to_f32(oa1.x), ozw1.x);
			float3 ovp2   = float3(s16_to_f32(oa2.x), ozw2.x);
			float3 ovn0   = float3(s16_to_f32(oa0.z), ozw0.y);
			float3 ovn1   = float3(s16_to_f32(oa1.z), ozw1.y);
			float3 ovn2   = float3(s16_to_f32(oa2.z), ozw2.y);
			float3 on_obj = hit_attribute(ovn0, ovn1, ovn2, obary);
			float3 ong    = cross(ovp1 - ovp0, ovp2 - ovp0);
			if (dot(ong, ong) <= 0.00000000000000000001) {
				ong = on_obj;
			}
			if (dot(ong, on_obj) < 0.0) {
				ong = -ong;
			}
			float3x3 oo2w  = ray_query_object_to_world(qo);
			float3   on    = normalize(oo2w * on_obj);
			float3   ong_w = normalize(oo2w * ong);
			if (dot(ong_w, ray_dir) > 0.001) {
				float out_dist = ohit_t - 0.0002;
				res.hit  = true;
				res.pos  = ro.origin + ro.direction * ohit_t;
				res.nor  = on;
				res.gnor = ong_w;
				res.dist = eff_off - out_dist;
				res.geom = ray_query_geometry(qo);
				break;
			}
			float oadv = ohit_t + 0.0002;
			ro.origin  = ro.origin + ro.direction * oadv;
			ro.max     = ro.max - oadv;
			if (ro.max <= 0.0002) {
				break;
			}
		}
	}
	return res;
}

float sample_curv_ring(int cx, int cy, int max_x, int max_y, int r, float3 pos, float3 n_c, float max_dist) {
	float3 two = float3(2.0, 2.0, 2.0);
	float3 one = float3(1.0, 1.0, 1.0);

	float3 p_l = float3(0.0, 0.0, 0.0);
	float3 n_l = float3(0.0, 0.0, 0.0);
	float  w_l = 0.0;
	float3 p_r = float3(0.0, 0.0, 0.0);
	float3 n_r = float3(0.0, 0.0, 0.0);
	float  w_r = 0.0;
	float3 p_u = float3(0.0, 0.0, 0.0);
	float3 n_u = float3(0.0, 0.0, 0.0);
	float  w_u = 0.0;
	float3 p_d = float3(0.0, 0.0, 0.0);
	float3 n_d = float3(0.0, 0.0, 0.0);
	float  w_d = 0.0;

	for (int k = -1; k <= 1; k += 1) {
		float w = 1.0;
		if (k == 0) {
			w = 2.0;
		}
		int ko = k * r;

		uint2  np_l = uint2(uint(clamp(cx - r, 0, max_x)), uint(clamp(cy + ko, 0, max_y)));
		float4 t_l  = mytexture0[np_l];
		if (t_l.a > 0.0 && (max_dist <= 0.0 || length(t_l.rgb - pos) <= max_dist)) {
			p_l += t_l.rgb * w;
			n_l += (mytexture2[np_l].rgb * two - one) * w;
			w_l += w;
		}

		uint2  np_r = uint2(uint(clamp(cx + r, 0, max_x)), uint(clamp(cy + ko, 0, max_y)));
		float4 t_r  = mytexture0[np_r];
		if (t_r.a > 0.0 && (max_dist <= 0.0 || length(t_r.rgb - pos) <= max_dist)) {
			p_r += t_r.rgb * w;
			n_r += (mytexture2[np_r].rgb * two - one) * w;
			w_r += w;
		}

		uint2  np_u = uint2(uint(clamp(cx + ko, 0, max_x)), uint(clamp(cy - r, 0, max_y)));
		float4 t_u  = mytexture0[np_u];
		if (t_u.a > 0.0 && (max_dist <= 0.0 || length(t_u.rgb - pos) <= max_dist)) {
			p_u += t_u.rgb * w;
			n_u += (mytexture2[np_u].rgb * two - one) * w;
			w_u += w;
		}

		uint2  np_d = uint2(uint(clamp(cx + ko, 0, max_x)), uint(clamp(cy + r, 0, max_y)));
		float4 t_d  = mytexture0[np_d];
		if (t_d.a > 0.0 && (max_dist <= 0.0 || length(t_d.rgb - pos) <= max_dist)) {
			p_d += t_d.rgb * w;
			n_d += (mytexture2[np_d].rgb * two - one) * w;
			w_d += w;
		}
	}

	float3 wp_l = pos;
	float3 wn_l = n_c;
	if (w_l > 0.0) {
		wp_l = p_l / w_l;
		wn_l = n_l / w_l;
	}
	float3 wp_r = pos;
	float3 wn_r = n_c;
	if (w_r > 0.0) {
		wp_r = p_r / w_r;
		wn_r = n_r / w_r;
	}
	float3 wp_u = pos;
	float3 wn_u = n_c;
	if (w_u > 0.0) {
		wp_u = p_u / w_u;
		wn_u = n_u / w_u;
	}
	float3 wp_d = pos;
	float3 wn_d = n_c;
	if (w_d > 0.0) {
		wp_d = p_d / w_d;
		wn_d = n_d / w_d;
	}

	float3 tx_raw = wp_r - wp_l;
	float  tx_len = length(tx_raw);
	float  cx_val = 0.0;
	if (tx_len > 0.000001) {
		float cx_scale = 1.0;
		if (w_l == 0.0 || w_r == 0.0) {
			cx_scale = 2.0;
		}
		cx_val = dot(wn_r - wn_l, tx_raw / tx_len) * cx_scale;
	}
	float3 ty_raw = wp_d - wp_u;
	float  ty_len = length(ty_raw);
	float  cy_val = 0.0;
	if (ty_len > 0.000001) {
		float cy_scale = 1.0;
		if (w_u == 0.0 || w_d == 0.0) {
			cy_scale = 2.0;
		}
		cy_val = dot(wn_d - wn_u, ty_raw / ty_len) * cy_scale;
	}
	return (cx_val + cy_val) * 0.5;
}

float3 get_ray_dir(uint2 pix, float2 tile_off, float2 full_dim, float3 avg_n) {
	if (constant_buffer.v2.x > 0.5 && constant_buffer.v2.z > 0.5) {
		float2 uv = (float2(float(pix.x), float(pix.y)) + tile_off + float2(0.5, 0.5)) / full_dim;
		float  sk = clamp(sample_lod(mytexture_env, sampler_linear, uv, 0.0).r, 0.0, 1.0);
		if (sk > 0.001) {
			float4 fn_tex = mytexture2[pix];
			if (fn_tex.a > 0.0) {
				float3 flat_n  = normalize(fn_tex.rgb);
				float3 blended = avg_n * (1.0 - sk) + flat_n * sk;
				float  blen    = length(blended);
				if (blen > 0.0001) {
					return blended / blen;
				}
			}
		}
	}
	return avg_n;
}

float eval_offset_curve(float ov, float base_off) {
	if (abs(ov - 0.50196) < 0.003) {
		return max(base_off, 0.0001);
	}
	if (ov < 0.50196) {
		float t = clamp(ov / 0.50196, 0.0, 1.0);
		return max(lerp(base_off * 0.15, base_off, t), 0.0002);
	}
	float t = clamp((ov - 0.50196) / (1.0 - 0.50196), 0.0, 1.0);
	return max(lerp(base_off, base_off * 2.5, t), 0.0002);
}

float get_eff_offset(uint2 pix, float2 tile_off, float2 full_dim, float base_off) {
	if (constant_buffer.v2.y > 0.5) {
		float2 inv_dim = float2(1.0 / full_dim.x, 1.0 / full_dim.y);
		float2 uv      = (float2(float(pix.x), float(pix.y)) + tile_off + float2(0.5, 0.5)) * inv_dim;
		float2 d       = inv_dim * float2(0.75, 0.75);
		float  ov      = (sample_lod(mytexture_env_cdf, sampler_linear, uv + float2(-d.x, -d.y), 0.0).r +
		                  sample_lod(mytexture_env_cdf, sampler_linear, uv + float2(d.x, -d.y), 0.0).r +
		                  sample_lod(mytexture_env_cdf, sampler_linear, uv + float2(-d.x, d.y), 0.0).r +
		                  sample_lod(mytexture_env_cdf, sampler_linear, uv + float2(d.x, d.y), 0.0).r) * 0.25;
		return eval_offset_curve(clamp(ov, 0.0, 1.0), base_off);
	}
	return max(base_off, 0.0001);
}

#[compute, threads(8, 8, 1)]
void raytrace() {
	uint3 id  = dispatch_thread_id();
	uint2 dim = texture_size(render_target);
	if (id.x >= dim.x || id.y >= dim.y) {
		return;
	}

	int    mode     = int(constant_buffer.v0.x + 0.5);
	float2 tile_off = constant_buffer.v3.xy;
	float2 full_dim = constant_buffer.v3.zw;
	if (full_dim.x < 1.0) {
		full_dim.x = float(dim.x);
	}
	if (full_dim.y < 1.0) {
		full_dim.y = float(dim.y);
	}

	if (mode == 5) {
		float4 c = mytexture2[id.xy];
		if (c.a > 0.5) {
			render_target[id.xy] = c;
			return;
		}
		int    max_x = int(dim.x) - 1;
		int    max_y = int(dim.y) - 1;
		int    cx    = int(id.x);
		int    cy    = int(id.y);
		float3 sum   = float3(0.0, 0.0, 0.0);
		float  cnt   = 0.0;
		for (int dy = -1; dy <= 1; dy += 1) {
			for (int dx = -1; dx <= 1; dx += 1) {
				uint2  np = uint2(uint(clamp(cx + dx, 0, max_x)), uint(clamp(cy + dy, 0, max_y)));
				float4 s  = mytexture2[np];
				if (s.a > 0.5) {
					sum += s.rgb;
					cnt += 1.0;
				}
			}
		}
		if (cnt > 0.0) {
			render_target[id.xy] = float4(sum / cnt, 1.0);
		}
		else {
			render_target[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		}
		return;
	}

	float4 tex0 = mytexture0[id.xy];
	if (tex0.a == 0.0) {
		render_target[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	int    max_x = int(dim.x) - 1;
	int    max_y = int(dim.y) - 1;
	int    cx    = int(id.x);
	int    cy    = int(id.y);
	uint2  p_l   = uint2(uint(clamp(cx - 1, 0, max_x)), id.y);
	uint2  p_r   = uint2(uint(clamp(cx + 1, 0, max_x)), id.y);
	uint2  p_u   = uint2(id.x, uint(clamp(cy - 1, 0, max_y)));
	uint2  p_d   = uint2(id.x, uint(clamp(cy + 1, 0, max_y)));
	float3 pos   = tex0.rgb;

	if (mode == 10) {
		float4 fc = mytexture2[id.xy];
		if (fc.a <= 0.0) {
			render_target[id.xy] = fc;
			return;
		}
		float2 suv = (float2(float(id.x), float(id.y)) + tile_off + float2(0.5, 0.5)) / full_dim;
		float  sk  = sample_lod(mytexture_env, sampler_linear, suv, 0.0).r;
		if (sk <= 0.001) {
			render_target[id.xy] = fc;
			return;
		}
		float4 meta0 = mytexture_env_cdf[uint2(uint(0), uint(0))];
		float4 meta1 = mytexture_env_cdf[uint2(uint(1), uint(0))];
		float  band  = meta0.w;
		if (band <= 0.00001 || meta1.w < 0.5) {
			render_target[id.xy] = fc;
			return;
		}
		float3 fn  = normalize(fc.rgb);
		float3 rel = (pos - meta0.xyz) * meta1.xyz;
		if (rel.x < 0.0 || rel.y < 0.0 || rel.z < 0.0 || rel.x >= 32.0 || rel.y >= 32.0 || rel.z >= 32.0) {
			render_target[id.xy] = float4(fn, 1.0);
			return;
		}
		int    gx   = clamp(int(floor(rel.x)), 0, 31);
		int    gy   = clamp(int(floor(rel.y)), 0, 31);
		int    gz   = clamp(int(floor(rel.z)), 0, 31);
		int    cidx = 2 + gx + gy * 32 + gz * 1024;
		float4 hdr  = mytexture_env_cdf[uint2(uint(cidx & 511), uint(cidx >> 9))];
		int    lst  = int(hdr.x + 0.5);
		int    cnt  = int(hdr.y + 0.5);
		if (cnt <= 0) {
			render_target[id.xy] = float4(fn, 1.0);
			return;
		}
		float3 acc = fn;
		for (int k = 0; k < cnt; k += 1) {
			int    ridx = 32770 + lst + k;
			int    sb   = int(mytexture_env_cdf[uint2(uint(ridx & 511), uint(ridx >> 9))].x + 0.5);
			float4 s0   = mytexture_env_cdf[uint2(uint(sb & 511), uint(sb >> 9))];
			int    sb1  = sb + 1;
			float4 s1   = mytexture_env_cdf[uint2(uint(sb1 & 511), uint(sb1 >> 9))];
			float3 ab   = s1.xyz - s0.xyz;
			float  elen = s1.w;
			float  tau  = clamp(dot(pos - s0.xyz, ab) / max(elen * elen, 0.00000001), 0.0, 1.0);
			float3 q    = s0.xyz + ab * tau;
			float  d    = length(pos - q);
			if (d < band) {
				int    sb2  = sb + 2;
				int    sb3  = sb + 3;
				float4 s2   = mytexture_env_cdf[uint2(uint(sb2 & 511), uint(sb2 >> 9))];
				float4 s3   = mytexture_env_cdf[uint2(uint(sb3 & 511), uint(sb3 >> 9))];
				float3 ne   = float3(s2.w, s3.w, s0.w);
				float  sa   = clamp((tau * elen) / band, 0.0, 1.0);
				sa          = sa * sa * (3.0 - 2.0 * sa);
				float  sb_t = clamp(((1.0 - tau) * elen) / band, 0.0, 1.0);
				sb_t        = sb_t * sb_t * (3.0 - 2.0 * sb_t);
				float  aa   = (1.0 - tau) * (1.0 - sa);
				float  ab_w = tau * (1.0 - sb_t);
				float  ae   = max(1.0 - aa - ab_w, 0.0);
				float3 g    = s2.xyz * aa + s3.xyz * ab_w + ne * ae;
				float  gl   = length(g);
				if (gl > 0.0001) {
					g = g / gl;
				}
				else {
					g = ne;
				}
				float u  = d / band;
				float om = 1.0 - u;
				float w  = (om * om * om) / (u * u + 0.00002);
				acc += g * w;
			}
		}
		float al = length(acc);
		if (al > 0.0001) {
			acc = acc / al;
		}
		else {
			acc = fn;
		}
		render_target[id.xy] = float4(acc, 1.0);
		return;
	}

	if (mode == 3) {
		float3 two = float3(2.0, 2.0, 2.0);
		float3 one = float3(1.0, 1.0, 1.0);
		float3 n_c = mytexture2[id.xy].rgb * two - one;

		float texel_step = 1000000.0;
		if (mytexture0[p_l].a > 0.0) {
			float dl = length(mytexture0[p_l].rgb - pos);
			if (dl > 0.0000001 && dl < texel_step) {
				texel_step = dl;
			}
		}
		if (mytexture0[p_r].a > 0.0) {
			float dr = length(mytexture0[p_r].rgb - pos);
			if (dr > 0.0000001 && dr < texel_step) {
				texel_step = dr;
			}
		}
		if (mytexture0[p_u].a > 0.0) {
			float du = length(mytexture0[p_u].rgb - pos);
			if (du > 0.0000001 && du < texel_step) {
				texel_step = du;
			}
		}
		if (mytexture0[p_d].a > 0.0) {
			float dd = length(mytexture0[p_d].rgb - pos);
			if (dd > 0.0000001 && dd < texel_step) {
				texel_step = dd;
			}
		}
		if (texel_step > 999999.0) {
			texel_step = 0.0;
		}

		float c = 0.0;
		if (full_dim.x >= 4095.5 || full_dim.y >= 4095.5) {
			c = 0.35 * sample_curv_ring(cx, cy, max_x, max_y, 1, pos, n_c, texel_step * 3.5) +
			    0.40 * sample_curv_ring(cx, cy, max_x, max_y, 2, pos, n_c, texel_step * 7.0) +
			    0.25 * sample_curv_ring(cx, cy, max_x, max_y, 4, pos, n_c, texel_step * 14.0);
		}
		else {
			c = 0.60 * sample_curv_ring(cx, cy, max_x, max_y, 1, pos, n_c, texel_step * 3.5) +
			    0.40 * sample_curv_ring(cx, cy, max_x, max_y, 2, pos, n_c, texel_step * 7.0);
		}

		float curv           = saturate(0.5 + c * constant_buffer.v1.z);
		render_target[id.xy] = float4(curv, curv, curv, 1.0);
		return;
	}

	if (mode == 9) {
		float3 nc    = normalize(mytexture1[id.xy].rgb);
		float3 c_sum = float3(0.0, 0.0, 0.0);
		float  w_sum = 0.0;
		for (int dy = -1; dy <= 1; dy += 1) {
			float wy = 1.0;
			if (dy == 0) {
				wy = 2.0;
			}
			for (int dx = -1; dx <= 1; dx += 1) {
				float wx = 1.0;
				if (dx == 0) {
					wx = 2.0;
				}
				uint2 np = uint2(uint(clamp(cx + dx, 0, max_x)), uint(clamp(cy + dy, 0, max_y)));
				if (mytexture0[np].a > 0.0) {
					float nd = max(dot(nc, normalize(mytexture1[np].rgb)), 0.0);
					float wn = nd * nd;
					wn       = wn * wn;
					wn       = wn * wn;
					wn       = wn * wn;
					float w  = wx * wy * wn;
					c_sum += mytexture2[np].rgb * w;
					w_sum += w;
				}
			}
		}
		float3 avg = mytexture2[id.xy].rgb;
		if (w_sum > 0.0001) {
			avg = c_sum / w_sum;
		}
		if (constant_buffer.v1.y > 0.5) {
			float3 dir = avg * float3(2.0, 2.0, 2.0) - float3(1.0, 1.0, 1.0);
			if (dot(dir, dir) > 0.0001) {
				dir = normalize(dir);
				avg = dir * float3(0.5, 0.5, 0.5) + float3(0.5, 0.5, 0.5);
			}
		}
		render_target[id.xy] = float4(avg, 1.0);
		return;
	}

	float3 smooth_n = normalize(mytexture1[id.xy].rgb);
	float  base_off = max(constant_buffer.v0.y, 0.0001);
	float3 ray_dir  = get_ray_dir(id.xy, tile_off, full_dim, smooth_n);
	float  eff_off  = get_eff_offset(id.xy, tile_off, full_dim, base_off);
	float  ray_dist = max(constant_buffer.v0.z, 0.001);
	float3 half3    = float3(0.5, 0.5, 0.5);

	if (mode == 0 || mode == 1) {
		float4 t_l   = mytexture0[p_l];
		float4 t_r   = mytexture0[p_r];
		float4 t_u   = mytexture0[p_u];
		float4 t_d   = mytexture0[p_d];
		float3 dp_dx = float3(0.0, 0.0, 0.0);
		float3 dp_dy = float3(0.0, 0.0, 0.0);
		if (t_r.a > 0.0 && t_l.a > 0.0) {
			float3 d1 = t_r.rgb - pos;
			float3 d2 = pos - t_l.rgb;
			float  l1 = length(d1);
			float  l2 = length(d2);
			if (l1 > l2 * 2.5) {
				dp_dx = d2;
			}
			else if (l2 > l1 * 2.5) {
				dp_dx = d1;
			}
			else {
				dp_dx = (d1 + d2) * 0.5;
			}
		}
		else if (t_r.a > 0.0) {
			dp_dx = t_r.rgb - pos;
		}
		else if (t_l.a > 0.0) {
			dp_dx = pos - t_l.rgb;
		}
		if (t_d.a > 0.0 && t_u.a > 0.0) {
			float3 d1 = t_d.rgb - pos;
			float3 d2 = pos - t_u.rgb;
			float  l1 = length(d1);
			float  l2 = length(d2);
			if (l1 > l2 * 2.5) {
				dp_dy = d2;
			}
			else if (l2 > l1 * 2.5) {
				dp_dy = d1;
			}
			else {
				dp_dy = (d1 + d2) * 0.5;
			}
		}
		else if (t_d.a > 0.0) {
			dp_dy = t_d.rgb - pos;
		}
		else if (t_u.a > 0.0) {
			dp_dy = pos - t_u.rgb;
		}

		float3 n_acc = float3(0.0, 0.0, 0.0);
		float  h_acc = 0.0;
		float  w_acc = 0.0;
		if (constant_buffer.v2.w > 0.5) {
			for (int k = 0; k < 4; k += 1) {
				float ox = 0.375;
				float oy = 0.125;
				if (k == 0) {
					ox = -0.375;
					oy = -0.125;
				}
				else if (k == 1) {
					ox = 0.125;
					oy = -0.375;
				}
				else if (k == 2) {
					ox = -0.125;
					oy = 0.375;
				}
				float3 sp = pos + dp_dx * ox + dp_dy * oy;
				hp_hit hs = trace_hp(sp, ray_dir, eff_off, ray_dist);
				if (hs.hit) {
					if (mode == 0) {
						n_acc += hs.nor;
					}
					else {
						float dh = saturate(0.5 + (eff_off - hs.dist) / (2.0 * base_off));
						h_acc += dh;
					}
					w_acc += 1.0;
				}
			}
		}
		else {
			for (int sy = -1; sy <= 1; sy += 1) {
				float wy = 1.0;
				if (sy == 0) {
					wy = 2.0;
				}
				for (int sx = -1; sx <= 1; sx += 1) {
					float wx = 1.0;
					if (sx == 0) {
						wx = 2.0;
					}
					float  w  = wx * wy;
					float3 sp = pos + dp_dx * (float(sx) * 0.45) + dp_dy * (float(sy) * 0.45);
					hp_hit hs = trace_hp(sp, ray_dir, eff_off, ray_dist);
					if (hs.hit) {
						if (mode == 0) {
							n_acc += hs.nor * w;
						}
						else {
							float dh = saturate(0.5 + (eff_off - hs.dist) / (2.0 * base_off));
							h_acc += dh * w;
						}
						w_acc += w;
					}
				}
			}
		}

		if (mode == 0) {
			float3 n_avg = smooth_n;
			if (w_acc > 0.0001 && dot(n_acc, n_acc) > 0.0001) {
				n_avg = normalize(n_acc);
			}
			render_target[id.xy] = float4(n_avg * half3 + half3, 1.0);
		}
		else {
			float ha = 0.5;
			if (w_acc > 0.0001) {
				ha = h_acc / w_acc;
			}
			render_target[id.xy] = float4(ha, ha, ha, 1.0);
		}
		return;
	}

	if (mode == 2) {
		hp_hit h = trace_hp(pos, ray_dir, eff_off, ray_dist);
		if (h.hit) {
			float gid = float(h.geom) + constant_buffer.v0.w * 37.0 + constant_buffer.v1.w + 1.0;
			float r_c = frac(sin(dot(float2(gid, gid * 20.0), float2(12.9898, 78.233))) * 43758.5453);
			float g_c = frac(sin(dot(float2(gid * 20.0, gid), float2(12.9898, 78.233))) * 43758.5453);
			float b_c = frac(sin(dot(float2(gid, gid * 40.0), float2(12.9898, 78.233))) * 43758.5453);
			render_target[id.xy] = float4(r_c, g_c, b_c, 1.0);
		}
		else {
			render_target[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		}
		return;
	}

	// Modes 6 (AO), 7 (Bent Normal), 8 (Thickness) traced from projected HP surface
	hp_hit h     = trace_hp(pos, ray_dir, eff_off, ray_dist);
	float  bias  = max(ray_dist * 0.0008, 0.0003);
	int    frame = int(constant_buffer.v0.w + 0.5);
	uint3  gid   = uint3(id.x + uint(tile_off.x + 0.5), id.y + uint(tile_off.y + 0.5), id.z);

	ray sr;
	sr.min = 0.0001;
	sr.max = ray_dist;

	if (mode == 6) {
		sr.origin   = h.pos + h.gnor * bias;
		float accum = 0.0;
		for (int i = 0; i < AO_SAMPLES; i += 1) {
			sr.direction = cos_weighted_hemisphere_direction(gid, h.nor, i, i, frame);
			ray_query q;
			ray_query_trace(q, scene, sr);
			if (!ray_query_hit(q)) {
				accum += 1.0;
			}
		}
		float ao = saturate(1.0 - (1.0 - accum / float(AO_SAMPLES)) * constant_buffer.v1.x);
		if (frame > 0) {
			float prev = render_target[id.xy].r;
			ao         = lerp(prev, ao, 1.0 / float(frame + 1));
		}
		render_target[id.xy] = float4(ao, ao, ao, 1.0);
		return;
	}

	if (mode == 7) {
		sr.origin    = h.pos + h.gnor * bias;
		float3 accum = float3(0.0, 0.0, 0.0);
		for (int i = 0; i < AO_SAMPLES; i += 1) {
			sr.direction = cos_weighted_hemisphere_direction(gid, h.nor, i, i, frame);
			ray_query q;
			ray_query_trace(q, scene, sr);
			if (!ray_query_hit(q)) {
				accum += sr.direction;
			}
		}
		float3 bn = normalize(accum / float(AO_SAMPLES) + h.nor * 0.0001) * half3 + half3;
		if (constant_buffer.v1.y > 0.0) {
			bn = float3(bn.x, bn.z, 1.0 - bn.y);
		}
		if (frame > 0) {
			float3 prev = render_target[id.xy].rgb;
			bn          = lerp(prev, bn, 1.0 / float(frame + 1));
		}
		render_target[id.xy] = float4(bn, 1.0);
		return;
	}

	// mode == 8: Thickness
	sr.origin   = h.pos - h.gnor * bias;
	float accum = 0.0;
	for (int i = 0; i < AO_SAMPLES; i += 1) {
		sr.direction = cos_weighted_hemisphere_direction(gid, -h.nor, i, i, frame);
		ray_query q;
		ray_query_trace(q, scene, sr);
		if (ray_query_hit(q)) {
			accum += saturate(ray_query_distance(q) / ray_dist);
		}
		else {
			accum += 1.0;
		}
	}
	float thick = accum / float(AO_SAMPLES);
	if (frame > 0) {
		float prev = render_target[id.xy].r;
		thick      = lerp(prev, thick, 1.0 / float(frame + 1));
	}
	render_target[id.xy] = float4(thick, thick, thick, 1.0);
}
