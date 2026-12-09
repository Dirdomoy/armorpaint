
cbuffer constant_buffer {
	float4 v0; // x: mode (0=NormalWS, 1=Height, 2=ID, 3=Curvature, 4=PackHeightToAlpha, 5=Pad1px, 6=AO, 7=Bent, 8=Thick, 9=BilateralDenoise), y: ray_offset, z: ray_distance, w: group_index or frame
	float4 v1; // x: ao_strength, y: up_axis, z: curv_strength, w: id_seed_offset
	float4 v2;
	float4 v3;
	float4 v4;
};

bvh   scene;
tex2d render_target;
tex2d mytexture0;
tex2d mytexture1;
tex2d mytexture2;
tex2d mytexture_env;
tex2d mytexture_sobol;
tex2d mytexture_scramble;
tex2d mytexture_rank;

const float INV_S16    = 0.000030518509476;
const float PI2        = 6.283185307;
const int   AO_SAMPLES = 32;

struct hp_hit {
	bool   hit;
	float3 pos;
	float3 nor;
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
	res.dist = eff_off;
	res.geom = uint(0);

	ray r;
	r.origin    = base_pos + ray_dir * eff_off;
	r.direction = -ray_dir;
	r.min       = 0.0001;
	r.max       = ray_dist + eff_off;

	float total_t = 0.0;
	for (int step = 0; step < 3; step += 1) {
		ray_query q;
		ray_query_trace(q, scene, r);
		if (!ray_query_hit(q)) {
			return res;
		}
		float hit_t = ray_query_distance(q);
		total_t += hit_t;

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

		if (dot(ng_w, ray_dir) > 0.0 || step == 2) {
			res.hit  = true;
			res.pos  = r.origin + r.direction * hit_t;
			res.nor  = n;
			res.dist = total_t;
			res.geom = ray_query_geometry(q);
			return res;
		}

		float adv = hit_t + 0.0004;
		total_t += 0.0004;
		r.origin = r.origin + r.direction * adv;
		r.max    = r.max - adv;
		if (r.max <= 0.0004) {
			return res;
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

#[compute, threads(8, 8, 1)]
void raytrace() {
	uint3 id  = dispatch_thread_id();
	uint2 dim = texture_size(render_target);
	if (id.x >= dim.x || id.y >= dim.y) {
		return;
	}

	int mode = int(constant_buffer.v0.x + 0.5);

	if (mode == 4) {
		float4 htex          = mytexture2[id.xy];
		render_target[id.xy] = float4(1.0, 0.3, 0.0, htex.r);
		return;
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
		if (dim.x >= uint(4096) || dim.y >= uint(4096)) {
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
	float3 ray_dir  = smooth_n;
	float  eff_off  = max(constant_buffer.v0.y, 0.0001);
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
			dp_dx = (t_r.rgb - t_l.rgb) * 0.5;
		}
		else if (t_r.a > 0.0) {
			dp_dx = t_r.rgb - pos;
		}
		else if (t_l.a > 0.0) {
			dp_dx = pos - t_l.rgb;
		}
		if (t_d.a > 0.0 && t_u.a > 0.0) {
			dp_dy = (t_d.rgb - t_u.rgb) * 0.5;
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
				if (mode == 0) {
					n_acc += hs.nor * w;
				}
				else {
					float dh = 0.5;
					if (hs.hit) {
						dh = saturate(0.5 + (eff_off - hs.dist) / (2.0 * eff_off));
					}
					h_acc += dh * w;
					w_acc += w;
				}
			}
		}

		if (mode == 0) {
			float3 n_avg         = normalize(n_acc);
			render_target[id.xy] = float4(n_avg * half3 + half3, 1.0);
		}
		else {
			float ha             = h_acc / w_acc;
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

	ray sr;
	sr.min = 0.0001;
	sr.max = ray_dist;

	if (mode == 6) {
		sr.origin   = h.pos + h.nor * bias;
		float accum = 0.0;
		for (int i = 0; i < AO_SAMPLES; i += 1) {
			sr.direction = cos_weighted_hemisphere_direction(id, h.nor, i, i, frame);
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
		sr.origin    = h.pos + h.nor * bias;
		float3 accum = float3(0.0, 0.0, 0.0);
		for (int i = 0; i < AO_SAMPLES; i += 1) {
			sr.direction = cos_weighted_hemisphere_direction(id, h.nor, i, i, frame);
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
	sr.origin   = h.pos - h.nor * bias;
	float accum = 0.0;
	for (int i = 0; i < AO_SAMPLES; i += 1) {
		sr.direction = cos_weighted_hemisphere_direction(id, -h.nor, i, i, frame);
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
