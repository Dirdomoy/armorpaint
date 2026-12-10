
#include "global.h"

any_array_t      *bake_groups              = NULL;
i32               bake_group_active        = -1;
u32               bake_maps_mask           = BAKE_MAP_NORMAL | BAKE_MAP_AO;
f32               bake_global_ray_offset   = 0.01f;
f32               bake_global_ray_distance = 1.0f;
bake_paint_mode_t bake_paint_mode          = BAKE_PAINT_NORMAL;
bool              bake_auto_rebake         = true;
bool              bake_quick_auto_rebake   = true;
bool              bake_show_overlay        = false;
bool              bake_show_cage           = false;
f32               bake_cage_opacity        = 0.35f;
bool              bake_show_skew           = false;
f32               bake_skew_preview_scale  = 0.35f;
f32               bake_paint_value         = 1.0f;

static slot_layer_t *bake_skew_layer   = NULL;
static slot_layer_t *bake_offset_layer = NULL;

static i32 bake_cached_as_group_idx = -1;
static u64 bake_cached_hp_hash      = 0;

static void bake_invalidate_tlas(void) {
	if (bake_cached_as_group_idx != -1 || bake_cached_hp_hash != 0) {
		_gpu_raytrace_as_init();
		_gpu_raytrace_as_build();
		bake_cached_as_group_idx = -1;
		bake_cached_hp_hash      = 0;
	}
}

static void bake_groups_clear_geo_cache(void);
static void bake_groups_destroy_control_layers(void);

void bake_groups_init(void) {
	if (bake_groups == NULL) {
		bake_groups = any_array_create(0);
	}
}

static void bake_group_destroy(bake_group_t *g) {
	if (g == NULL) {
		return;
	}
	free(g->name);
	if (g->lp_uids != NULL) {
		array_free(g->lp_uids);
		free(g->lp_uids);
	}
	if (g->hp_uids != NULL) {
		array_free(g->hp_uids);
		free(g->hp_uids);
	}
	free(g);
}

static void bake_groups_clear_previews(void);

void bake_groups_clear(void) {
	bake_groups_clear_previews();
	bake_groups_clear_geo_cache();
	bake_groups_destroy_control_layers();
	bake_invalidate_tlas();
	if (bake_groups == NULL) {
		return;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_destroy(bake_groups->buffer[i]);
	}
	bake_groups->length = 0;
	bake_group_active   = -1;
	bake_paint_mode     = BAKE_PAINT_NORMAL;
}

bake_group_t *bake_groups_add(const char *name) {
	bake_groups_init();
	bake_group_t *g          = calloc(1, sizeof(bake_group_t));
	g->name                  = name != NULL ? string_copy((char *)name) : string_copy(string_tmp("Group %d", bake_groups->length + 1));
	g->enabled               = true;
	g->expanded              = true;
	g->lp_uids               = i32_array_create(0);
	g->hp_uids               = i32_array_create(0);
	g->ray_offset            = bake_global_ray_offset;
	g->ray_distance          = bake_global_ray_distance;
	g->use_custom_ray_params = false;
	any_array_push(bake_groups, g);
	bake_group_active = bake_groups->length - 1;
	return g;
}

void bake_groups_remove(i32 index) {
	if (bake_groups == NULL || index < 0 || index >= bake_groups->length) {
		return;
	}
	bake_invalidate_tlas();
	bake_group_destroy(bake_groups->buffer[index]);
	array_splice(bake_groups, index, 1);
	if (bake_groups->length == 0) {
		bake_group_active = -1;
	}
	else if (bake_group_active >= bake_groups->length) {
		bake_group_active = bake_groups->length - 1;
	}
}

mesh_object_t *bake_groups_find_mesh(i32 uid) {
	if (g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return NULL;
	}
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (po->base->uid == uid) {
			return po;
		}
	}
	return NULL;
}

bool bake_groups_is_valid_mesh(mesh_object_t *po) {
	return po != NULL && po->data != NULL && po->data->index_array != NULL && po->data->index_array->length > 0 && po->data->_ != NULL &&
	       po->data->_->vertex_buffer != NULL && po->data->_->index_buffer != NULL && po->data->_->index_buffer->count > 0;
}

static void bake_group_validate_list(i32_array_t *uids) {
	for (i32 i = uids->length - 1; i >= 0; --i) {
		if (!bake_groups_is_valid_mesh(bake_groups_find_mesh(uids->buffer[i]))) {
			array_splice(uids, i, 1);
		}
	}
}

void bake_groups_validate(void) {
	if (bake_groups == NULL) {
		return;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		bake_group_validate_list(g->lp_uids);
		bake_group_validate_list(g->hp_uids);
	}
}

static bool bake_group_add_uid(i32_array_t *uids, i32 uid) {
	if (i32_array_index_of(uids, uid) >= 0 || !bake_groups_is_valid_mesh(bake_groups_find_mesh(uid))) {
		return false;
	}
	i32_array_push(uids, uid);
	return true;
}

bool bake_group_add_lp(bake_group_t *g, i32 uid) {
	return g != NULL && bake_group_add_uid(g->lp_uids, uid);
}

void bake_group_remove_lp(bake_group_t *g, i32 uid) {
	if (g != NULL) {
		i32_array_remove(g->lp_uids, uid);
	}
}

static bool bake_is_uid_in_any_lp(i32 uid) {
	if (bake_groups == NULL) {
		return false;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		if (i32_array_index_of(g->lp_uids, uid) >= 0) {
			return true;
		}
	}
	return false;
}

static bool bake_is_uid_in_any_hp(i32 uid) {
	if (bake_groups == NULL) {
		return false;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		if (i32_array_index_of(g->hp_uids, uid) >= 0) {
			return true;
		}
	}
	return false;
}

static void bake_sync_hp_visibility(void) {
	if (bake_groups == NULL || g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}
	bool changed = false;
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (!bake_groups_is_valid_mesh(po)) {
			continue;
		}
		i32 uid = po->base->uid;
		if (bake_is_uid_in_any_hp(uid) && !bake_is_uid_in_any_lp(uid) && po->base->visible) {
			po->base->visible = false;
			changed           = true;
		}
	}
	if (!changed) {
		return;
	}
	if (g_context->paint_object != NULL && !g_context->paint_object->base->visible) {
		for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
			mesh_object_t *po = g_project->_->paint_objects->buffer[i];
			if (bake_groups_is_valid_mesh(po) && po->base->visible) {
				context_select_paint_object(po);
				break;
			}
		}
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	ops_mesh_visibility_changed();
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
	ui_dock_redraw(TAB_AREA_SIDEBAR0);
}

bool bake_group_add_hp(bake_group_t *g, i32 uid) {
	if (g != NULL && bake_group_add_uid(g->hp_uids, uid)) {
		bake_invalidate_tlas();
		bake_sync_hp_visibility();
		return true;
	}
	return false;
}

void bake_group_remove_hp(bake_group_t *g, i32 uid) {
	if (g != NULL) {
		i32_array_remove(g->hp_uids, uid);
		bake_invalidate_tlas();
	}
}

// Returns 1 for LP, 2 for HP, 0 for unmatched; writes stripped base name into out_base (tmp)
static i32 bake_groups_classify_name(char *name, char **out_base) {
	static const char *lp_pre[] = {"lp_", "low_"};
	static const char *lp_suf[] = {"_lp", "_low"};
	static const char *hp_pre[] = {"hp_", "high_"};
	static const char *hp_suf[] = {"_hp", "_high"};

	char *lower = to_lower_case(name);
	i32   len   = string_length(name);

	for (i32 i = 0; i < 2; ++i) {
		i32 plen = string_length((char *)lp_pre[i]);
		if (len > plen && starts_with(lower, (char *)lp_pre[i])) {
			*out_base = substring(name, plen, len);
			return 1;
		}
		i32 slen = string_length((char *)lp_suf[i]);
		if (len > slen && ends_with(lower, (char *)lp_suf[i])) {
			*out_base = substring(name, 0, len - slen);
			return 1;
		}
	}
	for (i32 i = 0; i < 2; ++i) {
		i32 plen = string_length((char *)hp_pre[i]);
		if (len > plen && starts_with(lower, (char *)hp_pre[i])) {
			*out_base = substring(name, plen, len);
			return 2;
		}
		i32 slen = string_length((char *)hp_suf[i]);
		if (len > slen && ends_with(lower, (char *)hp_suf[i])) {
			*out_base = substring(name, 0, len - slen);
			return 2;
		}
	}
	return 0;
}

static bake_group_t *bake_groups_find_or_create(char *base_name) {
	char *lower = to_lower_case(base_name);
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		if (string_equals(to_lower_case(g->name), lower)) {
			return g;
		}
	}
	return bake_groups_add(base_name);
}

void bake_groups_auto_group(void) {
	bake_groups_init();
	bake_groups_validate();
	if (g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}

	i32 matched_lp = 0;
	i32 matched_hp = 0;

	// First pass: group LP meshes by exact stripped base name
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (!bake_groups_is_valid_mesh(po)) {
			continue;
		}
		char *base = NULL;
		if (bake_groups_classify_name(po->base->name, &base) == 1) {
			bake_group_t *g = bake_groups_find_or_create(base);
			if (bake_group_add_lp(g, po->base->uid)) {
				matched_lp++;
			}
		}
	}

	// Second pass: match HP meshes by exact name or "<group_name>_" prefix (longest wins)
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (!bake_groups_is_valid_mesh(po)) {
			continue;
		}
		char *base = NULL;
		if (bake_groups_classify_name(po->base->name, &base) != 2) {
			continue;
		}
		char         *base_lower = to_lower_case(base);
		bake_group_t *best       = NULL;
		i32           best_len   = -1;

		for (i32 j = 0; j < bake_groups->length; ++j) {
			bake_group_t *g      = bake_groups->buffer[j];
			char         *g_low  = to_lower_case(g->name);
			i32           g_len  = string_length(g_low);
			if (string_equals(base_lower, g_low)) {
				best = g;
				break;
			}
			char *prefix = string_tmp("%s_", g_low);
			if (starts_with(base_lower, prefix) && g_len > best_len) {
				best     = g;
				best_len = g_len;
			}
		}

		if (best == NULL) {
			best = bake_groups_find_or_create(base);
		}
		if (bake_group_add_hp(best, po->base->uid)) {
			matched_hp++;
		}
	}

	bake_sync_hp_visibility();
	console_info(string("Auto-Group: %d LP, %d HP matched into %d groups", matched_lp, matched_hp, bake_groups->length));
}

static bool bake_pending           = false;
static bool bake_pending_quick     = false;
static i32  bake_pending_group_idx = -2; // -2 = all enabled groups, >=0 = single group

static gpu_pipeline_t *bake_get_blend_pipe(gpu_texture_format_t fmt) {
	static gpu_pipeline_t *pipes[4] = {0};
	i32 idx = fmt == GPU_TEXTURE_FORMAT_RGBA32 ? 0 : fmt == GPU_TEXTURE_FORMAT_RGBA64 ? 1 : fmt == GPU_TEXTURE_FORMAT_RGBA128 ? 2 : 3;
	if (pipes[idx] != NULL) {
		return pipes[idx];
	}
	gpu_pipeline_t *p          = gpu_create_pipeline();
	p->vertex_shader           = sys_get_shader("layer_copy.vert");
	p->fragment_shader         = sys_get_shader("layer_copy.frag");
	gpu_vertex_structure_t *vs = calloc(1, sizeof(gpu_vertex_structure_t));
	gpu_vertex_structure_add(vs, "pos", GPU_VERTEX_DATA_F32_2X);
	gpu_vertex_structure_add(vs, "tex", GPU_VERTEX_DATA_F32_2X);
	gpu_vertex_structure_add(vs, "col", GPU_VERTEX_DATA_F32_4X);
	p->input_layout            = vs;
	p->blend_source            = GPU_BLEND_ONE;
	p->blend_destination       = GPU_BLEND_INV_SOURCE_ALPHA;
	p->alpha_blend_source      = GPU_BLEND_ONE;
	p->alpha_blend_destination = GPU_BLEND_INV_SOURCE_ALPHA;
	p->color_attachment_count  = 1;
	p->color_attachment[0]     = fmt;
	gpu_pipeline_compile(p);
	pipes[idx] = p;
	return p;
}

static void bake_composite_masked(gpu_texture_t *dst, gpu_texture_t *src) {
	draw_begin(dst, false, 0);
	draw_set_pipeline(bake_get_blend_pipe(dst->format));
	draw_scaled_image(src, 0, 0, dst->width, dst->height);
	draw_set_pipeline(NULL);
	draw_end();
}

static void bake_copy_full(gpu_texture_t *dst, gpu_texture_t *src) {
	draw_begin(dst, true, 0x00000000);
	draw_set_pipeline(dst->format == GPU_TEXTURE_FORMAT_RGBA64 ? pipes_copy64 : pipes_copy);
	draw_scaled_image(src, 0, 0, dst->width, dst->height);
	draw_set_pipeline(NULL);
	draw_end();
}

typedef struct bake_mesh_geo {
	mesh_data_t  *md;
	i32           vert_count;
	i32           idx_count;
	f32           scale_pos;
	f32           world_cell;
	gpu_buffer_t *averaged_vb;
	gpu_buffer_t *flat_vb;
	gpu_buffer_t *flat_ib;
	gpu_buffer_t *cage_vb;
	gpu_buffer_t *skew_needles_vb;
	gpu_buffer_t *skew_needles_ib;
} bake_mesh_geo_t;

static bake_mesh_geo_t *bake_geo_cache     = NULL;
static i32              bake_geo_cache_len = 0;
static i32              bake_geo_cache_cap = 0;

static void bake_geo_free_entry(bake_mesh_geo_t *e) {
	if (e->averaged_vb != NULL) {
		gpu_buffer_destroy(e->averaged_vb);
		e->averaged_vb = NULL;
	}
	if (e->flat_vb != NULL) {
		gpu_buffer_destroy(e->flat_vb);
		e->flat_vb = NULL;
	}
	if (e->flat_ib != NULL) {
		gpu_buffer_destroy(e->flat_ib);
		e->flat_ib = NULL;
	}
	if (e->cage_vb != NULL) {
		gpu_buffer_destroy(e->cage_vb);
		e->cage_vb = NULL;
	}
	if (e->skew_needles_vb != NULL) {
		gpu_buffer_destroy(e->skew_needles_vb);
		e->skew_needles_vb = NULL;
	}
	if (e->skew_needles_ib != NULL) {
		gpu_buffer_destroy(e->skew_needles_ib);
		e->skew_needles_ib = NULL;
	}
}

static void bake_groups_clear_geo_cache(void) {
	for (i32 i = 0; i < bake_geo_cache_len; ++i) {
		bake_geo_free_entry(&bake_geo_cache[i]);
	}
	free(bake_geo_cache);
	bake_geo_cache     = NULL;
	bake_geo_cache_len = 0;
	bake_geo_cache_cap = 0;
}

static gpu_vertex_structure_t bake_fixed_gbuffer_vs(void) {
	gpu_vertex_structure_t vs = {0};
	gpu_vertex_structure_add(&vs, "pos", GPU_VERTEX_DATA_I16_4X_NORM);
	gpu_vertex_structure_add(&vs, "nor", GPU_VERTEX_DATA_I16_2X_NORM);
	gpu_vertex_structure_add(&vs, "tex", GPU_VERTEX_DATA_I16_2X_NORM);
	return vs;
}

static i16 bake_f32_to_s16(f32 v) {
	f32 c = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
	i32 r = (i32)roundf(c * 32767.0f);
	if (r < -32767) r = -32767;
	if (r > 32767) r = 32767;
	return (i16)r;
}

typedef struct bake_pos_hash_slot {
	u64 key;
	f32 nx;
	f32 ny;
	f32 nz;
	u8  used;
} bake_pos_hash_slot_t;

static inline u64 bake_pos_key(i16 x, i16 y, i16 z) {
	return ((u64)(u16)x << 32) | ((u64)(u16)y << 16) | (u64)(u16)z;
}

static inline u32 bake_hash_u64(u64 k) {
	k ^= k >> 33;
	k *= 0xff51afd7ed558ccdULL;
	k ^= k >> 33;
	k *= 0xc4ceb9fe1a85ec53ULL;
	k ^= k >> 33;
	return (u32)k;
}

static bake_pos_hash_slot_t *bake_hash_find_or_insert(bake_pos_hash_slot_t *tbl, u32 mask, u64 key) {
	u32 idx = bake_hash_u64(key) & mask;
	while (tbl[idx].used && tbl[idx].key != key) {
		idx = (idx + 1) & mask;
	}
	if (!tbl[idx].used) {
		tbl[idx].key  = key;
		tbl[idx].nx   = 0.0f;
		tbl[idx].ny   = 0.0f;
		tbl[idx].nz   = 0.0f;
		tbl[idx].used = 1;
	}
	return &tbl[idx];
}

static f32 bake_compute_scene_lp_diag(void) {
	if (bake_groups == NULL || bake_groups->length == 0) {
		return 2.0f;
	}
	f32  wmin_x = 1e9f, wmin_y = 1e9f, wmin_z = 1e9f;
	f32  wmax_x = -1e9f, wmax_y = -1e9f, wmax_z = -1e9f;
	bool any = false;
	for (i32 gi = 0; gi < bake_groups->length; ++gi) {
		bake_group_t *g = bake_groups->buffer[gi];
		if (!g->enabled) {
			continue;
		}
		for (i32 li = 0; li < g->lp_uids->length; ++li) {
			mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
			if (!bake_groups_is_valid_mesh(lp)) {
				continue;
			}
			vertex_array_t *pva = mesh_data_get_vertex_array(lp->data, "pos");
			if (pva == NULL || pva->values->length < 4) {
				continue;
			}
			lp->base->transform->scale_world = lp->data->scale_pos;
			transform_build_matrix(lp->base->transform);
			const f32 *m  = lp->base->transform->world_unpack.m;
			const i16 *pb = pva->values->buffer;
			i32        nv = pva->values->length / 4;
			i16        lx0 = 32767, ly0 = 32767, lz0 = 32767;
			i16        lx1 = -32767, ly1 = -32767, lz1 = -32767;
			for (i32 v = 0; v < nv; ++v) {
				i16 x = pb[v * 4 + 0], y = pb[v * 4 + 1], z = pb[v * 4 + 2];
				if (x < lx0) lx0 = x;
				if (y < ly0) ly0 = y;
				if (z < lz0) lz0 = z;
				if (x > lx1) lx1 = x;
				if (y > ly1) ly1 = y;
				if (z > lz1) lz1 = z;
			}
			f32 xs[2] = {lx0 / 32767.0f, lx1 / 32767.0f};
			f32 ys[2] = {ly0 / 32767.0f, ly1 / 32767.0f};
			f32 zs[2] = {lz0 / 32767.0f, lz1 / 32767.0f};
			for (i32 c = 0; c < 8; ++c) {
				f32 x  = xs[c & 1], y = ys[(c >> 1) & 1], z = zs[(c >> 2) & 1];
				f32 wx = m[0] * x + m[4] * y + m[8] * z + m[12];
				f32 wy = m[1] * x + m[5] * y + m[9] * z + m[13];
				f32 wz = m[2] * x + m[6] * y + m[10] * z + m[14];
				if (wx < wmin_x) wmin_x = wx;
				if (wy < wmin_y) wmin_y = wy;
				if (wz < wmin_z) wmin_z = wz;
				if (wx > wmax_x) wmax_x = wx;
				if (wy > wmax_y) wmax_y = wy;
				if (wz > wmax_z) wmax_z = wz;
			}
			any = true;
		}
	}
	if (!any) {
		return 2.0f;
	}
	f32 dx = wmax_x - wmin_x, dy = wmax_y - wmin_y, dz = wmax_z - wmin_z;
	return fmaxf(sqrtf(dx * dx + dy * dy + dz * dz), 0.05f);
}

static f32 bake_mesh_world_scale(mesh_object_t *po) {
	po->base->transform->scale_world = po->data->scale_pos;
	transform_build_matrix(po->base->transform);
	const f32 *m  = po->base->transform->world_unpack.m;
	f32        sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
	f32        sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
	f32        sz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
	f32        s  = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
	return fmaxf(s, 1e-5f);
}

static void bake_build_geo_buffers(bake_mesh_geo_t *e, mesh_object_t *po, bool build_cage, bool build_needles, f32 world_cell) {
	mesh_data_t    *md     = po->data;
	vertex_array_t *pos_va = mesh_data_get_vertex_array(md, "pos");
	vertex_array_t *nor_va = mesh_data_get_vertex_array(md, "nor");
	vertex_array_t *tex_va = mesh_data_get_vertex_array(md, "tex");
	if (pos_va == NULL || nor_va == NULL || md->index_array == NULL || md->index_array->length < 3) {
		return;
	}
	i32        num_verts = pos_va->values->length / 4;
	i32        idx_count = md->index_array->length;
	i32        tri_count = idx_count / 3;
	const i16 *pos_buf   = pos_va->values->buffer;
	const i16 *nor_buf   = nor_va->values->buffer;
	const i16 *tex_buf   = tex_va != NULL ? tex_va->values->buffer : NULL;
	const u32 *ind_buf   = md->index_array->buffer;
	if (num_verts <= 0 || tri_count <= 0) {
		return;
	}

	// Build welded angle-weighted normal hash table keyed by exact quantized i16 (px, py, pz)
	u32 tbl_size = 16;
	while (tbl_size < (u32)num_verts * 2) {
		tbl_size <<= 1;
	}
	u32                   mask = tbl_size - 1;
	bake_pos_hash_slot_t *tbl  = calloc(tbl_size, sizeof(bake_pos_hash_slot_t));

	f32 *tri_fn = malloc((size_t)tri_count * 3 * sizeof(f32));
	for (i32 t = 0; t < tri_count; ++t) {
		u32 i0 = ind_buf[t * 3 + 0];
		u32 i1 = ind_buf[t * 3 + 1];
		u32 i2 = ind_buf[t * 3 + 2];
		if ((i32)i0 >= num_verts || (i32)i1 >= num_verts || (i32)i2 >= num_verts) {
			tri_fn[t * 3 + 0] = 0.0f;
			tri_fn[t * 3 + 1] = 0.0f;
			tri_fn[t * 3 + 2] = 1.0f;
			continue;
		}
		f32 p0x = pos_buf[i0 * 4 + 0] / 32767.0f;
		f32 p0y = pos_buf[i0 * 4 + 1] / 32767.0f;
		f32 p0z = pos_buf[i0 * 4 + 2] / 32767.0f;
		f32 p1x = pos_buf[i1 * 4 + 0] / 32767.0f;
		f32 p1y = pos_buf[i1 * 4 + 1] / 32767.0f;
		f32 p1z = pos_buf[i1 * 4 + 2] / 32767.0f;
		f32 p2x = pos_buf[i2 * 4 + 0] / 32767.0f;
		f32 p2y = pos_buf[i2 * 4 + 1] / 32767.0f;
		f32 p2z = pos_buf[i2 * 4 + 2] / 32767.0f;

		f32 e10x = p1x - p0x, e10y = p1y - p0y, e10z = p1z - p0z;
		f32 e20x = p2x - p0x, e20y = p2y - p0y, e20z = p2z - p0z;
		f32 e21x = p2x - p1x, e21y = p2y - p1y, e21z = p2z - p1z;

		f32 fnx = e10y * e20z - e10z * e20y;
		f32 fny = e10z * e20x - e10x * e20z;
		f32 fnz = e10x * e20y - e10y * e20x;
		f32 fl  = sqrtf(fnx * fnx + fny * fny + fnz * fnz);
		if (fl > 1e-10f) {
			fnx /= fl;
			fny /= fl;
			fnz /= fl;
			tri_fn[t * 3 + 0] = fnx;
			tri_fn[t * 3 + 1] = fny;
			tri_fn[t * 3 + 2] = fnz;

			f32 l10 = sqrtf(e10x * e10x + e10y * e10y + e10z * e10z);
			f32 l20 = sqrtf(e20x * e20x + e20y * e20y + e20z * e20z);
			f32 l21 = sqrtf(e21x * e21x + e21y * e21y + e21z * e21z);

			f32 a0 = 1.0f, a1 = 1.0f, a2 = 1.0f;
			if (l10 > 1e-8f && l20 > 1e-8f) {
				f32 d = (e10x * e20x + e10y * e20y + e10z * e20z) / (l10 * l20);
				a0    = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
			}
			if (l10 > 1e-8f && l21 > 1e-8f) {
				f32 d = (-e10x * e21x - e10y * e21y - e10z * e21z) / (l10 * l21);
				a1    = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
			}
			if (l20 > 1e-8f && l21 > 1e-8f) {
				f32 d = (e20x * e21x + e20y * e21y + e20z * e21z) / (l20 * l21);
				a2    = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
			}

			u32 ids[3] = {i0, i1, i2};
			f32 ang[3] = {a0, a1, a2};
			for (i32 k = 0; k < 3; ++k) {
				u32                   vi = ids[k];
				u64                   kv = bake_pos_key(pos_buf[vi * 4 + 0], pos_buf[vi * 4 + 1], pos_buf[vi * 4 + 2]);
				bake_pos_hash_slot_t *sl = bake_hash_find_or_insert(tbl, mask, kv);
				sl->nx += fnx * ang[k];
				sl->ny += fny * ang[k];
				sl->nz += fnz * ang[k];
			}
		}
		else {
			f32 nx = nor_buf[i0 * 2 + 0] / 32767.0f;
			f32 ny = nor_buf[i0 * 2 + 1] / 32767.0f;
			f32 nz = pos_buf[i0 * 4 + 3] / 32767.0f;
			f32 nl = sqrtf(nx * nx + ny * ny + nz * nz);
			if (nl > 1e-6f) {
				nx /= nl;
				ny /= nl;
				nz /= nl;
			}
			else {
				nx = 0.0f;
				ny = 0.0f;
				nz = 1.0f;
			}
			tri_fn[t * 3 + 0] = nx;
			tri_fn[t * 3 + 1] = ny;
			tri_fn[t * 3 + 2] = nz;
		}
	}

	gpu_vertex_structure_t vs = bake_fixed_gbuffer_vs();
	f32 *avg_v_nor            = (build_needles || build_cage) ? malloc((size_t)num_verts * 3 * sizeof(f32)) : NULL;

	if (e->averaged_vb == NULL) {
		e->averaged_vb = gpu_create_vertex_buffer((uint32_t)num_verts, &vs);
		i16 *dst       = (i16 *)gpu_vertex_buffer_lock(e->averaged_vb);
		for (i32 v = 0; v < num_verts; ++v) {
			i16 px = pos_buf[v * 4 + 0];
			i16 py = pos_buf[v * 4 + 1];
			i16 pz = pos_buf[v * 4 + 2];
			bake_pos_hash_slot_t *sl = bake_hash_find_or_insert(tbl, mask, bake_pos_key(px, py, pz));
			f32 nx = sl->nx, ny = sl->ny, nz = sl->nz;
			f32 nl = sqrtf(nx * nx + ny * ny + nz * nz);
			if (nl > 1e-6f) {
				nx /= nl;
				ny /= nl;
				nz /= nl;
			}
			else {
				nx = nor_buf[v * 2 + 0] / 32767.0f;
				ny = nor_buf[v * 2 + 1] / 32767.0f;
				nz = pos_buf[v * 4 + 3] / 32767.0f;
				nl = sqrtf(nx * nx + ny * ny + nz * nz);
				if (nl > 1e-6f) {
					nx /= nl;
					ny /= nl;
					nz /= nl;
				}
				else {
					nx = 0.0f;
					ny = 0.0f;
					nz = 1.0f;
				}
			}
			if (avg_v_nor != NULL) {
				avg_v_nor[v * 3 + 0] = nx;
				avg_v_nor[v * 3 + 1] = ny;
				avg_v_nor[v * 3 + 2] = nz;
			}
			dst[v * 8 + 0] = px;
			dst[v * 8 + 1] = py;
			dst[v * 8 + 2] = pz;
			dst[v * 8 + 3] = bake_f32_to_s16(nz);
			dst[v * 8 + 4] = bake_f32_to_s16(nx);
			dst[v * 8 + 5] = bake_f32_to_s16(ny);
			dst[v * 8 + 6] = tex_buf != NULL ? tex_buf[v * 2 + 0] : 0;
			dst[v * 8 + 7] = tex_buf != NULL ? tex_buf[v * 2 + 1] : 0;
		}
		gpu_vertex_buffer_unlock(e->averaged_vb);
	}
	else if (avg_v_nor != NULL) {
		for (i32 v = 0; v < num_verts; ++v) {
			bake_pos_hash_slot_t *sl = bake_hash_find_or_insert(tbl, mask, bake_pos_key(pos_buf[v * 4 + 0], pos_buf[v * 4 + 1], pos_buf[v * 4 + 2]));
			f32 nx = sl->nx, ny = sl->ny, nz = sl->nz;
			f32 nl = sqrtf(nx * nx + ny * ny + nz * nz);
			if (nl > 1e-6f) {
				nx /= nl;
				ny /= nl;
				nz /= nl;
			}
			else {
				nx = nor_buf[v * 2 + 0] / 32767.0f;
				ny = nor_buf[v * 2 + 1] / 32767.0f;
				nz = pos_buf[v * 4 + 3] / 32767.0f;
			}
			avg_v_nor[v * 3 + 0] = nx;
			avg_v_nor[v * 3 + 1] = ny;
			avg_v_nor[v * 3 + 2] = nz;
		}
	}

	if (e->flat_vb == NULL) {
		e->flat_vb   = gpu_create_vertex_buffer((uint32_t)(tri_count * 3), &vs);
		i16 *fdst    = (i16 *)gpu_vertex_buffer_lock(e->flat_vb);
		for (i32 t = 0; t < tri_count; ++t) {
			i16 fnx = bake_f32_to_s16(tri_fn[t * 3 + 0]);
			i16 fny = bake_f32_to_s16(tri_fn[t * 3 + 1]);
			i16 fnz = bake_f32_to_s16(tri_fn[t * 3 + 2]);
			for (i32 k = 0; k < 3; ++k) {
				u32  vi = ind_buf[t * 3 + k];
				i32  dv = (t * 3 + k) * 8;
				if ((i32)vi < num_verts) {
					fdst[dv + 0] = pos_buf[vi * 4 + 0];
					fdst[dv + 1] = pos_buf[vi * 4 + 1];
					fdst[dv + 2] = pos_buf[vi * 4 + 2];
					fdst[dv + 3] = fnz;
					fdst[dv + 4] = fnx;
					fdst[dv + 5] = fny;
					fdst[dv + 6] = tex_buf != NULL ? tex_buf[vi * 2 + 0] : 0;
					fdst[dv + 7] = tex_buf != NULL ? tex_buf[vi * 2 + 1] : 0;
				}
			}
		}
		gpu_vertex_buffer_unlock(e->flat_vb);

		e->flat_ib = gpu_create_index_buffer((uint32_t)(tri_count * 3));
		u32 *idst  = gpu_index_buffer_lock(e->flat_ib);
		for (i32 i = 0; i < tri_count * 3; ++i) {
			idst[i] = (u32)i;
		}
		gpu_index_buffer_unlock(e->flat_ib);
	}

	if (build_cage && e->cage_vb == NULL) {
		e->cage_vb = gpu_create_vertex_buffer((uint32_t)(tri_count * 3), &vs);
		i16 *cdst  = (i16 *)gpu_vertex_buffer_lock(e->cage_vb);
		for (i32 t = 0; t < tri_count; ++t) {
			for (i32 k = 0; k < 3; ++k) {
				u32 vi = ind_buf[t * 3 + k];
				i32 dv = (t * 3 + k) * 8;
				if ((i32)vi < num_verts) {
					cdst[dv + 0] = pos_buf[vi * 4 + 0];
					cdst[dv + 1] = pos_buf[vi * 4 + 1];
					cdst[dv + 2] = pos_buf[vi * 4 + 2];
					cdst[dv + 3] = bake_f32_to_s16(avg_v_nor[vi * 3 + 2]);
					cdst[dv + 4] = bake_f32_to_s16(avg_v_nor[vi * 3 + 0]);
					cdst[dv + 5] = bake_f32_to_s16(avg_v_nor[vi * 3 + 1]);
					cdst[dv + 6] = tex_buf != NULL ? tex_buf[vi * 2 + 0] : 0;
					cdst[dv + 7] = tex_buf != NULL ? tex_buf[vi * 2 + 1] : 0;
				}
			}
		}
		gpu_vertex_buffer_unlock(e->cage_vb);
	}

	if (build_needles && e->skew_needles_vb == NULL) {
		f32 min_x = 1e9f, min_y = 1e9f, min_z = 1e9f;
		for (i32 v = 0; v < num_verts; ++v) {
			f32 vx = pos_buf[v * 4 + 0] / 32767.0f;
			f32 vy = pos_buf[v * 4 + 1] / 32767.0f;
			f32 vz = pos_buf[v * 4 + 2] / 32767.0f;
			if (vx < min_x) min_x = vx;
			if (vy < min_y) min_y = vy;
			if (vz < min_z) min_z = vz;
		}
		f32 w_scale    = bake_mesh_world_scale(po);
		f32 local_cell = fmaxf(world_cell / w_scale, 1e-5f);
		e->world_cell  = world_cell;

		i32                   max_needles = 48000;
		u32                   ctbl_size   = 262144;
		u32                   cmask       = ctbl_size - 1;
		bake_pos_hash_slot_t *ctbl        = calloc(ctbl_size, sizeof(bake_pos_hash_slot_t));
		f32                  *tmp_samples = malloc((size_t)max_needles * 11 * sizeof(f32));
		i32                   out_i       = 0;

		const f32 sides[4] = {-1.0f, 1.0f, 1.0f, -1.0f};
		const f32 tips[4]  = {0.0f, 0.0f, 1.0f, 1.0f};

		for (i32 t = 0; t < tri_count && out_i < max_needles; ++t) {
			u32 i0 = ind_buf[t * 3 + 0];
			u32 i1 = ind_buf[t * 3 + 1];
			u32 i2 = ind_buf[t * 3 + 2];
			if ((i32)i0 >= num_verts || (i32)i1 >= num_verts || (i32)i2 >= num_verts) {
				continue;
			}
			f32 p0x = pos_buf[i0 * 4 + 0] / 32767.0f, p0y = pos_buf[i0 * 4 + 1] / 32767.0f, p0z = pos_buf[i0 * 4 + 2] / 32767.0f;
			f32 p1x = pos_buf[i1 * 4 + 0] / 32767.0f, p1y = pos_buf[i1 * 4 + 1] / 32767.0f, p1z = pos_buf[i1 * 4 + 2] / 32767.0f;
			f32 p2x = pos_buf[i2 * 4 + 0] / 32767.0f, p2y = pos_buf[i2 * 4 + 1] / 32767.0f, p2z = pos_buf[i2 * 4 + 2] / 32767.0f;

			f32 e01    = (p1x - p0x) * (p1x - p0x) + (p1y - p0y) * (p1y - p0y) + (p1z - p0z) * (p1z - p0z);
			f32 e12    = (p2x - p1x) * (p2x - p1x) + (p2y - p1y) * (p2y - p1y) + (p2z - p1z) * (p2z - p1z);
			f32 e20    = (p0x - p2x) * (p0x - p2x) + (p0y - p2y) * (p0y - p2y) + (p0z - p2z) * (p0z - p2z);
			f32 max_e2 = e01 > e12 ? (e01 > e20 ? e01 : e20) : (e12 > e20 ? e12 : e20);
			i32 steps  = (i32)ceilf(sqrtf(max_e2) / local_cell);
			if (steps < 1) steps = 1;
			if (steps > 16) steps = 16;

			f32 fnx = tri_fn[t * 3 + 0], fny = tri_fn[t * 3 + 1], fnz = tri_fn[t * 3 + 2];
			f32 u0  = tex_buf != NULL ? tex_buf[i0 * 2 + 0] / 32767.0f : 0.0f;
			f32 v0  = tex_buf != NULL ? tex_buf[i0 * 2 + 1] / 32767.0f : 0.0f;
			f32 u1  = tex_buf != NULL ? tex_buf[i1 * 2 + 0] / 32767.0f : 0.0f;
			f32 v1  = tex_buf != NULL ? tex_buf[i1 * 2 + 1] / 32767.0f : 0.0f;
			f32 u2  = tex_buf != NULL ? tex_buf[i2 * 2 + 0] / 32767.0f : 0.0f;
			f32 v2  = tex_buf != NULL ? tex_buf[i2 * 2 + 1] / 32767.0f : 0.0f;

			for (i32 a = 0; a < steps && out_i < max_needles; ++a) {
				for (i32 b = 0; b < steps - a && out_i < max_needles; ++b) {
					f32 w0 = (a + 0.3333f) / (f32)steps;
					f32 w1 = (b + 0.3333f) / (f32)steps;
					f32 w2 = 1.0f - w0 - w1;
					f32 cx = p0x * w0 + p1x * w1 + p2x * w2;
					f32 cy = p0y * w0 + p1y * w1 + p2y * w2;
					f32 cz = p0z * w0 + p1z * w1 + p2z * w2;

					i32 gx = (i32)floorf((cx - min_x) / local_cell);
					i32 gy = (i32)floorf((cy - min_y) / local_cell);
					i32 gz = (i32)floorf((cz - min_z) / local_cell);
					u64 ck = ((u64)(u32)(gx & 0xFFFFF) << 40) | ((u64)(u32)(gy & 0xFFFFF) << 20) | (u64)(u32)(gz & 0xFFFFF);
					u32 idx = bake_hash_u64(ck) & cmask;
					while (ctbl[idx].used && ctbl[idx].key != ck) {
						idx = (idx + 1) & cmask;
					}
					if (ctbl[idx].used) {
						continue;
					}
					ctbl[idx].key  = ck;
					ctbl[idx].used = 1;

					f32 anx = avg_v_nor[i0 * 3 + 0] * w0 + avg_v_nor[i1 * 3 + 0] * w1 + avg_v_nor[i2 * 3 + 0] * w2;
					f32 any = avg_v_nor[i0 * 3 + 1] * w0 + avg_v_nor[i1 * 3 + 1] * w1 + avg_v_nor[i2 * 3 + 1] * w2;
					f32 anz = avg_v_nor[i0 * 3 + 2] * w0 + avg_v_nor[i1 * 3 + 2] * w1 + avg_v_nor[i2 * 3 + 2] * w2;
					f32 al  = sqrtf(anx * anx + any * any + anz * anz);
					if (al > 1e-6f) {
						anx /= al;
						any /= al;
						anz /= al;
					}
					else {
						anx = fnx;
						any = fny;
						anz = fnz;
					}
					f32 u = u0 * w0 + u1 * w1 + u2 * w2;
					f32 v = v0 * w0 + v1 * w1 + v2 * w2;

					i32 so             = out_i * 11;
					tmp_samples[so + 0]  = cx;
					tmp_samples[so + 1]  = cy;
					tmp_samples[so + 2]  = cz;
					tmp_samples[so + 3]  = anx;
					tmp_samples[so + 4]  = any;
					tmp_samples[so + 5]  = anz;
					tmp_samples[so + 6]  = fnx;
					tmp_samples[so + 7]  = fny;
					tmp_samples[so + 8]  = fnz;
					tmp_samples[so + 9]  = u;
					tmp_samples[so + 10] = v;
					out_i++;
				}
			}
		}
		free(ctbl);

		if (out_i > 0) {
			gpu_vertex_structure_t nvs = {0};
			gpu_vertex_structure_add(&nvs, "pos", GPU_VERTEX_DATA_F32_4X);
			gpu_vertex_structure_add(&nvs, "anor", GPU_VERTEX_DATA_F32_4X);
			gpu_vertex_structure_add(&nvs, "fnor", GPU_VERTEX_DATA_F32_4X);
			gpu_vertex_structure_add(&nvs, "tex", GPU_VERTEX_DATA_F32_2X);
			e->skew_needles_vb = gpu_create_vertex_buffer((uint32_t)(out_i * 4), &nvs);
			e->skew_needles_ib = gpu_create_index_buffer((uint32_t)(out_i * 6));
			f32 *nv            = (f32 *)gpu_vertex_buffer_lock(e->skew_needles_vb);
			u32 *ni            = gpu_index_buffer_lock(e->skew_needles_ib);
			for (i32 s = 0; s < out_i; ++s) {
				i32 so = s * 11;
				for (i32 k = 0; k < 4; ++k) {
					i32 vo     = (s * 4 + k) * 14;
					nv[vo + 0] = tmp_samples[so + 0];
					nv[vo + 1] = tmp_samples[so + 1];
					nv[vo + 2] = tmp_samples[so + 2];
					nv[vo + 3] = sides[k];
					nv[vo + 4] = tmp_samples[so + 3];
					nv[vo + 5] = tmp_samples[so + 4];
					nv[vo + 6] = tmp_samples[so + 5];
					nv[vo + 7] = tips[k];
					nv[vo + 8] = tmp_samples[so + 6];
					nv[vo + 9] = tmp_samples[so + 7];
					nv[vo + 10] = tmp_samples[so + 8];
					nv[vo + 11] = 0.0f;
					nv[vo + 12] = tmp_samples[so + 9];
					nv[vo + 13] = tmp_samples[so + 10];
				}
				u32 vb_base   = (u32)(s * 4);
				ni[s * 6 + 0] = vb_base + 0;
				ni[s * 6 + 1] = vb_base + 1;
				ni[s * 6 + 2] = vb_base + 2;
				ni[s * 6 + 3] = vb_base + 0;
				ni[s * 6 + 4] = vb_base + 2;
				ni[s * 6 + 5] = vb_base + 3;
			}
			gpu_vertex_buffer_unlock(e->skew_needles_vb);
			gpu_index_buffer_unlock(e->skew_needles_ib);
		}
		free(tmp_samples);
	}

	free(avg_v_nor);
	free(tri_fn);
	free(tbl);
}

static bake_mesh_geo_t *bake_get_mesh_geo(mesh_object_t *po, bool need_cage, bool need_needles, f32 world_cell) {
	if (!bake_groups_is_valid_mesh(po)) {
		return NULL;
	}
	mesh_data_t    *md         = po->data;
	vertex_array_t *pos_va     = mesh_data_get_vertex_array(md, "pos");
	i32             vert_count = pos_va != NULL ? pos_va->values->length / 4 : 0;
	i32             idx_count  = md->index_array->length;
	bake_mesh_geo_t *entry     = NULL;
	for (i32 i = 0; i < bake_geo_cache_len; ++i) {
		if (bake_geo_cache[i].md == md) {
			entry = &bake_geo_cache[i];
			break;
		}
	}
	if (entry == NULL) {
		if (bake_geo_cache_len >= bake_geo_cache_cap) {
			i32 new_cap    = bake_geo_cache_cap == 0 ? 16 : bake_geo_cache_cap * 2;
			bake_geo_cache = realloc(bake_geo_cache, (size_t)new_cap * sizeof(bake_mesh_geo_t));
			bake_geo_cache_cap = new_cap;
		}
		entry = &bake_geo_cache[bake_geo_cache_len++];
		memset(entry, 0, sizeof(bake_mesh_geo_t));
		entry->md         = md;
		entry->vert_count = vert_count;
		entry->idx_count  = idx_count;
		entry->scale_pos  = md->scale_pos;
	}
	else if (entry->vert_count != vert_count || entry->idx_count != idx_count || entry->scale_pos != md->scale_pos) {
		bake_geo_free_entry(entry);
		entry->vert_count = vert_count;
		entry->idx_count  = idx_count;
		entry->scale_pos  = md->scale_pos;
	}

	if (need_needles && entry->skew_needles_vb != NULL && fabsf(entry->world_cell - world_cell) > world_cell * 0.05f) {
		gpu_buffer_destroy(entry->skew_needles_vb);
		entry->skew_needles_vb = NULL;
		if (entry->skew_needles_ib != NULL) {
			gpu_buffer_destroy(entry->skew_needles_ib);
			entry->skew_needles_ib = NULL;
		}
	}

	if (entry->averaged_vb == NULL || entry->flat_vb == NULL || (need_cage && entry->cage_vb == NULL) ||
	    (need_needles && entry->skew_needles_vb == NULL)) {
		bake_build_geo_buffers(entry, po, need_cage, need_needles, world_cell);
	}
	return entry;
}

static gpu_pipeline_t *bake_gbuffer_get_fixed_pipe(void) {
	static gpu_pipeline_t *pipe = NULL;
	if (pipe != NULL) {
		return pipe;
	}
	pipe                         = gpu_create_pipeline();
	pipe->vertex_shader          = sys_get_shader("bake_gbuffer.vert");
	pipe->fragment_shader        = sys_get_shader("bake_gbuffer.frag");
	gpu_vertex_structure_t *vs   = calloc(1, sizeof(gpu_vertex_structure_t));
	*vs                          = bake_fixed_gbuffer_vs();
	pipe->input_layout           = vs;
	pipe->color_attachment_count = 2;
	pipe->color_attachment[0]    = GPU_TEXTURE_FORMAT_RGBA128;
	pipe->color_attachment[1]    = GPU_TEXTURE_FORMAT_RGBA64;
	pipe->cull_mode              = GPU_CULL_MODE_NONE;
	pipe->depth_write            = false;
	gpu_pipeline_compile(pipe);
	return pipe;
}

static gpu_pipeline_t *bake_gbuffer_get_pipe(mesh_data_t *data) {
	static gpu_pipeline_t *pipes[8] = {0};
	static i32             count    = 0;
	gpu_vertex_structure_t *st      = &data->_->structure;
	for (i32 i = 0; i < count; ++i) {
		gpu_vertex_structure_t *vs    = pipes[i]->input_layout;
		bool                    match = vs->size == st->size;
		for (i32 j = 0; match && j < vs->size; ++j) {
			match = vs->elements[j].data == st->elements[j].data;
		}
		if (match) {
			return pipes[i];
		}
	}
	if (count >= 8) {
		return NULL;
	}
	gpu_pipeline_t *pipe         = gpu_create_pipeline();
	pipe->vertex_shader          = sys_get_shader("bake_gbuffer.vert");
	pipe->fragment_shader        = sys_get_shader("bake_gbuffer.frag");
	gpu_vertex_structure_t *vs   = calloc(1, sizeof(gpu_vertex_structure_t));
	*vs                          = *st;
	pipe->input_layout           = vs;
	pipe->color_attachment_count = 2;
	pipe->color_attachment[0]    = GPU_TEXTURE_FORMAT_RGBA128;
	pipe->color_attachment[1]    = GPU_TEXTURE_FORMAT_RGBA64;
	pipe->cull_mode              = GPU_CULL_MODE_NONE;
	pipe->depth_write            = false;
	gpu_pipeline_compile(pipe);
	pipes[count++] = pipe;
	return pipe;
}

static void bake_ensure_rt(const char *name, i32 w, i32 h, const char *fmt_str, gpu_texture_format_t fmt_enum) {
	render_target_t *rt = any_map_get(render_path_render_targets, (char *)name);
	if (rt != NULL && (rt->width != w || rt->height != h || rt->_image == NULL || rt->_image->format != fmt_enum)) {
		if (rt->_image != NULL) {
			gpu_delete_texture(rt->_image);
		}
		rt->width  = w;
		rt->height = h;
		rt->format = (char *)fmt_str;
		rt->_image = gpu_create_render_target(w, h, fmt_enum);
		return;
	}
	if (rt == NULL) {
		render_target_t *t = render_target_create();
		t->name            = (char *)name;
		t->width           = w;
		t->height          = h;
		t->format          = (char *)fmt_str;
		render_path_create_render_target(t);
	}
}

static void bake_release_rt(const char *name) {
	render_target_t *rt = any_map_get(render_path_render_targets, (char *)name);
	if (rt != NULL) {
		if (rt->_image != NULL) {
			gpu_delete_texture(rt->_image);
		}
		map_delete(render_path_render_targets, (char *)name);
		free(rt);
	}
}

static void bake_release_temp_targets(void) {
	gpu_execute_and_wait();
	bake_release_rt("baketex0");
	bake_release_rt("baketex1");
	bake_release_rt("baketex2");
	bake_release_rt("baketex_flat");
	gpu_execute_and_wait();
	gpu_cleanup();
}

static void bake_ensure_targets(i32 w, i32 h, bool need_flat) {
	bake_ensure_rt("baketex0", w, h, "RGBA128", GPU_TEXTURE_FORMAT_RGBA128);
	bake_ensure_rt("baketex1", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	bake_ensure_rt("baketex2", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	if (need_flat) {
		bake_ensure_rt("baketex_flat", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	}
	else {
		bake_release_rt("baketex_flat");
	}
	if (render_path_raytrace_f32a == NULL) {
		render_path_raytrace_f32a = f32_array_create(36);
	}
}

static void bake_reset_layer_channels(slot_layer_t *l, u32 flag) {
	l->paint_base         = flag != BAKE_MAP_NORMAL && flag != BAKE_MAP_AO;
	l->paint_opac         = false;
	l->paint_occ          = flag == BAKE_MAP_AO;
	l->paint_rough        = false;
	l->paint_met          = false;
	l->paint_nor          = flag == BAKE_MAP_NORMAL;
	l->paint_nor_blend    = flag == BAKE_MAP_NORMAL;
	l->paint_height       = flag == BAKE_MAP_HEIGHT;
	l->paint_height_blend = flag == BAKE_MAP_HEIGHT;
	l->paint_emis         = false;
	l->paint_subs         = false;
}

static slot_layer_t *bake_get_or_create_layer(const char *name, u32 flag, bool clear_if_new) {
	for (i32 i = 0; i < g_project->_->layers->length; ++i) {
		slot_layer_t *l = g_project->_->layers->buffer[i];
		if (l->name != NULL && string_equals(l->name, (char *)name)) {
			bake_reset_layer_channels(l, flag);
			l->object_mask = 0;
			return l;
		}
	}
	if (g_project->_->layers->length > layers_max_layers) {
		return NULL;
	}
	slot_layer_t *l = slot_layer_create("", LAYER_SLOT_TYPE_LAYER, NULL);
	if (l == NULL) {
		return NULL;
	}
	l->name        = string_copy((char *)name);
	l->object_mask = 0;
	bake_reset_layer_channels(l, flag);
	l->visible = (flag == BAKE_MAP_NORMAL || flag == BAKE_MAP_AO);
	array_insert(g_project->_->layers, g_project->_->layers->length, l);
	tab_stages_add_layer(l->name);
	if (clear_if_new) {
		slot_layer_clear(l, 0x00000000, NULL, 1.0f, layers_default_rough, 0.0f);
	}
	return l;
}

static void bake_delete_layer_by_name(const char *name) {
	if (g_project == NULL || g_project->_ == NULL || g_project->_->layers == NULL || g_project->_->layers->length <= 1) {
		return;
	}
	for (i32 i = g_project->_->layers->length - 1; i >= 0; --i) {
		slot_layer_t *l = g_project->_->layers->buffer[i];
		if (l->name != NULL && string_equals(l->name, (char *)name) && g_project->_->layers->length > 1) {
			slot_layer_delete(l);
		}
	}
}

static bool bake_load_rt_shader(const char *base_name) {
	buffer_t *shader = data_get_blob(string("%s%s", (char *)base_name, render_path_raytrace_ext));
	if (shader == NULL) {
		console_error(string("Bake Groups: failed to load raytrace shader '%s'", (char *)base_name));
		return false;
	}
	_gpu_raytrace_init(shader);
	return true;
}

static void bake_run_proj(gpu_texture_t *t0, gpu_texture_t *t1, gpu_texture_t *t2, gpu_texture_t *env, gpu_texture_t *sobol, gpu_texture_t *scramble,
                          gpu_texture_t *rank, gpu_texture_t *offset_tex, gpu_texture_t *dst, f32 mode, f32 off, f32 dist, f32 gi, f32 ao_str, f32 up_axis,
                          f32 curv_str, f32 id_seed, f32 use_skew, f32 use_offset, f32 use_flat) {
	gpu_texture_t *env_safe = env != NULL ? env : t0;
	gpu_texture_t *off_safe = offset_tex != NULL ? offset_tex : env_safe;
	gpu_raytrace_set_textures(t0, t1, t2, env_safe, sobol, scramble, rank, off_safe);
	f32 *f = render_path_raytrace_f32a->buffer;
	f[0]   = mode;
	f[1]   = off;
	f[2]   = dist;
	f[3]   = gi;
	f[4]   = ao_str;
	f[5]   = up_axis;
	f[6]   = curv_str;
	f[7]   = id_seed;
	f[8]   = use_skew;
	f[9]   = use_offset;
	f[10]  = use_flat;
	f[11]  = 0.0f;
	_gpu_raytrace_dispatch_rays(dst, render_path_raytrace_f32a);
}

static void bake_run_proj_accum(gpu_texture_t *t0, gpu_texture_t *t1, gpu_texture_t *tflat, gpu_texture_t *skew_tex, gpu_texture_t *offset_tex,
                                gpu_texture_t *saved_envmap, gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank, gpu_texture_t *dst,
                                f32 mode, f32 off, f32 dist, f32 ao_str, f32 up_axis) {
	i32            frames   = (dst->width >= 8192 || dst->height >= 8192) ? 2 : ((dst->width >= 4096 || dst->height >= 4096) ? 4 : 6);
	gpu_texture_t *env_bind = skew_tex != NULL ? skew_tex : saved_envmap;
	f32            use_sk   = skew_tex != NULL ? 1.0f : 0.0f;
	f32            use_of   = offset_tex != NULL ? 1.0f : 0.0f;
	for (i32 frame = 0; frame < frames; ++frame) {
		bake_run_proj(t0, t1, tflat, env_bind, sobol, scramble, rank, offset_tex, dst, mode, off, dist, (f32)frame, ao_str, up_axis, 1.25f, 0.0f,
		              use_sk, use_of, 1.0f);
		gpu_execute_and_wait();
	}
}

static void bake_denoise_group_layer(slot_layer_t *layer, gpu_texture_t *b0, gpu_texture_t *b1, gpu_texture_t *b2, gpu_texture_t *env,
                                     gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank, bool is_normal_map) {
	bake_composite_masked(layer->texpaint, b2);
	i32 passes = (b2->width >= 4096 || b2->height >= 4096) ? 2 : 1;
	for (i32 p = 0; p < passes; ++p) {
		bake_run_proj(b0, b1, layer->texpaint, env, sobol, scramble, rank, env, b2, 9.0f, 0.0f, 1.0f, 0.0f, 1.0f, is_normal_map ? 1.0f : 0.0f, 1.0f,
		              0.0f, 0.0f, 0.0f, 0.0f);
		gpu_execute_and_wait();
		bake_composite_masked(layer->texpaint, b2);
	}
}

static u64 bake_compute_hp_hash(bake_group_t *g) {
	u64 h = 14695981039346656037ULL;
	for (i32 i = 0; i < g->hp_uids->length; ++i) {
		mesh_object_t *hp = bake_groups_find_mesh(g->hp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(hp)) {
			continue;
		}
		h ^= (u64)(u32)hp->base->uid;
		h *= 1099511628211ULL;
		h ^= (u64)(uintptr_t)hp->data->_->vertex_buffer;
		h *= 1099511628211ULL;
		h ^= (u64)(uintptr_t)hp->data->_->index_buffer;
		h *= 1099511628211ULL;
		h ^= (u64)hp->data->_->index_buffer->count;
		h *= 1099511628211ULL;
		const u32 *m = (const u32 *)hp->base->transform->world_unpack.m;
		for (i32 j = 0; j < 16; ++j) {
			h ^= (u64)m[j];
			h *= 1099511628211ULL;
		}
	}
	return h;
}

static void bake_exec_group(bake_group_t *g, i32 gi, u32 effective_mask, gpu_texture_t *saved_envmap, gpu_texture_t *sobol, gpu_texture_t *scramble,
                            gpu_texture_t *rank, slot_layer_t *layer_nor, slot_layer_t *layer_ao, slot_layer_t *layer_curv, slot_layer_t *layer_height,
                            slot_layer_t *layer_thick, slot_layer_t *layer_bent, slot_layer_t *layer_objid, slot_layer_t *layer_matid) {
	render_target_t *baketex0     = any_map_get(render_path_render_targets, "baketex0");
	render_target_t *baketex1     = any_map_get(render_path_render_targets, "baketex1");
	render_target_t *baketex2     = any_map_get(render_path_render_targets, "baketex2");
	render_target_t *baketex_flat = any_map_get(render_path_render_targets, "baketex_flat");

	// 1. Rasterize only this group's LP meshes into baketex0 (wpos), baketex1 (averaged_normal), baketex_flat (flat_normal)
	if (g_context->merged_object != NULL) {
		g_context->merged_object->base->visible = false;
	}
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		po->base->visible = false;
	}

	render_path_set_target("baketex0", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
	render_path_end();
	render_path_set_target("baketex1", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
	render_path_end();
	if (baketex_flat != NULL) {
		render_path_set_target("baketex_flat", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
		render_path_end();
	}

	gpu_pipeline_t *fpipe     = bake_gbuffer_get_fixed_pipe();
	string_array_t *init_add  = any_array_create_from_raw((void *[]){"baketex1"}, 1);
	string_array_t *flat_add  = baketex_flat != NULL ? any_array_create_from_raw((void *[]){"baketex_flat"}, 1) : NULL;
	i32             drawn_lp  = 0;
	for (i32 i = 0; i < g->lp_uids->length; ++i) {
		mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(lp)) {
			continue;
		}
		bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, false, false, 1.0f);
		if (geo == NULL || geo->averaged_vb == NULL || geo->flat_vb == NULL || fpipe == NULL) {
			continue;
		}
		lp->base->transform->scale_world = lp->data->scale_pos;
		transform_build_matrix(lp->base->transform);
		mat4_t nmat = mat4_transpose(mat4_inv(lp->base->transform->world));

		// Pass A: averaged_normal -> baketex1 (closed cage across hard edges)
		render_path_set_target("baketex0", init_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
		gpu_set_pipeline(fpipe);
		gpu_set_mat4(0, lp->base->transform->world_unpack);
		gpu_set_mat4(64, nmat);
		gpu_set_vertex_buffer(geo->averaged_vb);
		gpu_set_index_buffer(lp->data->_->index_buffer);
		gpu_draw();
		render_path_end();

		// Pass B: flat_normal -> baketex_flat (only when skew_map exists)
		if (flat_add != NULL) {
			render_path_set_target("baketex0", flat_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
			gpu_set_pipeline(fpipe);
			gpu_set_mat4(0, lp->base->transform->world_unpack);
			gpu_set_mat4(64, nmat);
			gpu_set_vertex_buffer(geo->flat_vb);
			gpu_set_index_buffer(geo->flat_ib);
			gpu_draw();
			render_path_end();
		}

		drawn_lp++;
	}
	array_free(init_add);
	free(init_add);
	if (flat_add != NULL) {
		array_free(flat_add);
		free(flat_add);
	}
	if (drawn_lp == 0) {
		return;
	}

	// 2. Build (or reuse cached) isolated TLAS from this group's HP meshes
	for (i32 i = 0; i < g->hp_uids->length; ++i) {
		mesh_object_t *hp = bake_groups_find_mesh(g->hp_uids->buffer[i]);
		if (bake_groups_is_valid_mesh(hp)) {
			hp->base->transform->scale_world = hp->data->scale_pos;
			transform_build_matrix(hp->base->transform);
		}
	}
	u64 cur_hp_hash = bake_compute_hp_hash(g);
	if (bake_cached_as_group_idx != gi || bake_cached_hp_hash != cur_hp_hash) {
		_gpu_raytrace_as_init();
		i32 added_hp = 0;
		for (i32 i = 0; i < g->hp_uids->length; ++i) {
			mesh_object_t *hp = bake_groups_find_mesh(g->hp_uids->buffer[i]);
			if (!bake_groups_is_valid_mesh(hp)) {
				continue;
			}
			_gpu_raytrace_as_add(hp->data->_->vertex_buffer, hp->data->_->index_buffer, hp->base->transform->world_unpack, NULL);
			added_hp++;
		}
		if (added_hp == 0) {
			return;
		}
		_gpu_raytrace_as_build();
		bake_cached_as_group_idx = gi;
		bake_cached_hp_hash      = cur_hp_hash;
	}

	f32 ray_off  = g->use_custom_ray_params ? g->ray_offset : bake_global_ray_offset;
	f32 ray_dist = g->use_custom_ray_params ? g->ray_distance : bake_global_ray_distance;

	if (!bake_load_rt_shader("raytrace_bake_proj")) {
		return;
	}

	gpu_texture_t *skew_tex   = bake_groups_get_skew_map();
	gpu_texture_t *offset_tex = bake_groups_get_offset_map();
	gpu_texture_t *tflat      = baketex_flat != NULL ? baketex_flat->_image : baketex1->_image;
	gpu_texture_t *env_skew   = skew_tex != NULL ? skew_tex : saved_envmap;
	f32            use_skew   = (skew_tex != NULL && baketex_flat != NULL) ? 1.0f : 0.0f;
	f32            use_offset = offset_tex != NULL ? 1.0f : 0.0f;
	f32            use_flat   = baketex_flat != NULL ? 1.0f : 0.0f;

	// 3A. Maps using baketex0 + baketex1 + baketex_flat + skew/offset maps
	if ((effective_mask & BAKE_MAP_HEIGHT) != 0 && layer_height != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 1.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat);
		bake_composite_masked(layer_height->texpaint, baketex2->_image);
	}
	if ((effective_mask & BAKE_MAP_OBJECTID) != 0 && layer_objid != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 2.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat);
		bake_composite_masked(layer_objid->texpaint, baketex2->_image);
	}
	if ((effective_mask & BAKE_MAP_MATERIALID) != 0 && layer_matid != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 2.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 113.0f, use_skew, use_offset, use_flat);
		bake_composite_masked(layer_matid->texpaint, baketex2->_image);
	}
	if ((effective_mask & BAKE_MAP_AO) != 0 && layer_ao != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
		                    6.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_ao, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, false);
	}
	if ((effective_mask & BAKE_MAP_BENT_NORMAL) != 0 && layer_bent != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
		                    7.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_bent, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, true);
	}
	if ((effective_mask & BAKE_MAP_THICKNESS) != 0 && layer_thick != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
		                    8.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_thick, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, false);
	}

	// 3B. Curvature + Normal last (reuses baketex2 for HP world normals and baketex1 for Curvature / padding ping-pong)
	if ((effective_mask & (BAKE_MAP_NORMAL | BAKE_MAP_CURVATURE)) != 0) {
		bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 0.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat);
		gpu_execute_and_wait();

		if ((effective_mask & BAKE_MAP_CURVATURE) != 0 && layer_curv != NULL) {
			bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex1->_image,
			              3.0f, ray_off, ray_dist, (f32)gi, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
			bake_composite_masked(layer_curv->texpaint, baketex1->_image);
		}

		if ((effective_mask & BAKE_MAP_NORMAL) != 0 && layer_nor != NULL) {
			// Pad baketex2 by 2 passes before tangent conversion so UV border texels do not sample (0,0,0)
			bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex1->_image,
			              5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
			gpu_execute_and_wait();
			bake_run_proj(baketex0->_image, baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex2->_image,
			              5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
			gpu_execute_and_wait();

			i32              steps       = g_config->undo_steps > 0 ? g_config->undo_steps : 1;
			i32              prev_i      = history_undo_i - 1 < 0 ? steps - 1 : history_undo_i - 1;
			char            *undo_key    = string("texpaint_undo%d", prev_i);
			render_target_t *rt_undo     = any_map_get(render_path_render_targets, undo_key);
			bool             temp_undo   = (rt_undo == NULL);
			render_target_t  tmp_rt      = {0};
			gpu_texture_t   *_saved_undo = NULL;
			if (temp_undo) {
				tmp_rt.name   = undo_key;
				tmp_rt.width  = baketex2->width;
				tmp_rt.height = baketex2->height;
				tmp_rt.format = "RGBA64";
				tmp_rt._image = baketex2->_image;
				any_map_set(render_path_render_targets, undo_key, &tmp_rt);
			}
			else {
				_saved_undo     = rt_undo->_image;
				rt_undo->_image = baketex2->_image;
			}

			bake_paint_mode_t saved_pm = bake_paint_mode;
			bake_paint_mode            = BAKE_PAINT_NORMAL;
			g_context->tool            = TOOL_TYPE_BAKE;
			g_context->bake_type       = BAKE_TYPE_NORMAL;
			g_context->layer           = layer_nor;
			make_material_parse_paint_material(false);

			string_array_t *nor_add = any_array_create_from_raw(
			    (void *[]){string_tmp("texpaint_nor%d", layer_nor->id), string_tmp("texpaint_pack%d", layer_nor->id), "texpaint_blend0"}, 3);
			char *dst_name = string("texpaint%d", layer_nor->id);
			char *depth_rt = render_path_base_has_paint_depth() ? "main_paint" : "main";
			bool  use_gb0  = g_context->xray || g_config->brush_angle_reject || context_is_decal();
			for (i32 i = 0; i < g->lp_uids->length; ++i) {
				mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
				if (!bake_groups_is_valid_mesh(lp)) {
					continue;
				}
				lp->base->visible       = true;
				g_context->paint_object = lp;
				render_path_set_target(dst_name, nor_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
				render_path_bind_target(depth_rt, "gbufferD");
				if (use_gb0) {
					render_path_bind_target("gbuffer0", "gbuffer0");
				}
				render_path_bind_target("texpaint_blend1", "paintmask");
				if (g_context->colorid_picked) {
					render_path_bind_target("texpaint_colorid", "texpaint_colorid");
				}
				render_path_paint_draw_target();
				lp->base->visible = false;
			}
			array_free(nor_add);
			free(nor_add);
			free(dst_name);
			bake_paint_mode = saved_pm;
			if (temp_undo) {
				map_delete(render_path_render_targets, undo_key);
			}
			else {
				rt_undo->_image = _saved_undo;
			}
			free(undo_key);
		}
	}

	g->dirty = false;
	gpu_execute_and_wait();
}

static void bake_pad_texture(gpu_texture_t *tex, gpu_texture_t *b0, gpu_texture_t *b1, gpu_texture_t *b2, gpu_texture_t *env, gpu_texture_t *sobol,
                             gpu_texture_t *scramble, gpu_texture_t *rank, i32 passes) {
	if (tex == NULL || !bake_load_rt_shader("raytrace_bake_proj")) {
		return;
	}
	for (i32 p = 0; p < passes; ++p) {
		bake_run_proj(b0, b1, tex, env, sobol, scramble, rank, env, b2, 5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.0f);
		bake_copy_full(tex, b2);
	}
	gpu_execute_and_wait();
}

static void bake_groups_exec_next_frame(void *_) {
	bake_pending = false;
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0 || bake_maps_mask == 0) {
		return;
	}
	if (g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}

	bool full_bake = (bake_pending_group_idx == -2);
	if (!full_bake && (bake_pending_group_idx < 0 || bake_pending_group_idx >= bake_groups->length)) {
		return;
	}

	i32 active_count = 0;
	for (i32 i = 0; i < bake_groups->length; ++i) {
		if (!full_bake && i != bake_pending_group_idx) {
			continue;
		}
		bake_group_t *g = bake_groups->buffer[i];
		if ((full_bake && !g->enabled) || g->lp_uids->length == 0 || g->hp_uids->length == 0) {
			continue;
		}
		active_count++;
	}
	if (active_count == 0) {
		console_info("Bake Groups: no ready groups (need >= 1 LP and >= 1 HP).");
		return;
	}

	gpu_texture_t *saved_draw_cur = _draw_current;
	bool           was_gpu_in_use = gpu_in_use;
	if (was_gpu_in_use) {
		draw_end();
	}

	i32 res_x = config_get_texture_res_x();
	i32 res_y = config_get_texture_res_y();

	bool quick_only     = bake_pending_quick && (bake_maps_mask & BAKE_MAP_NORMAL) != 0;
	u32  effective_mask = quick_only ? BAKE_MAP_NORMAL : bake_maps_mask;

	if (full_bake) {
		bake_invalidate_tlas();
		if (!quick_only) {
			if ((bake_maps_mask & BAKE_MAP_NORMAL) == 0) bake_delete_layer_by_name("Baked_Normal");
			if ((bake_maps_mask & BAKE_MAP_AO) == 0) bake_delete_layer_by_name("Baked_AO");
			if ((bake_maps_mask & BAKE_MAP_CURVATURE) == 0) bake_delete_layer_by_name("Baked_Curvature");
			if ((bake_maps_mask & BAKE_MAP_HEIGHT) == 0) bake_delete_layer_by_name("Baked_Height");
			if ((bake_maps_mask & BAKE_MAP_THICKNESS) == 0) bake_delete_layer_by_name("Baked_Thickness");
			if ((bake_maps_mask & BAKE_MAP_BENT_NORMAL) == 0) bake_delete_layer_by_name("Baked_BentNormal");
			if ((bake_maps_mask & BAKE_MAP_OBJECTID) == 0) bake_delete_layer_by_name("Baked_ObjectID");
			if ((bake_maps_mask & BAKE_MAP_MATERIALID) == 0) bake_delete_layer_by_name("Baked_MaterialID");
			gpu_execute_and_wait();
		}
	}

	// Pre-resize control maps before allocating 4K G-buffers so old control textures are freed first
	bake_groups_get_skew_map();
	bake_groups_get_offset_map();

	gpu_execute_and_wait();
	gpu_cleanup();
	bake_ensure_targets(res_x, res_y, bake_skew_layer != NULL);

	if (!g_context->envmap_loaded) {
		context_load_envmap();
		context_update_envmap();
	}
	world_data_t  *probe        = scene_world;
	gpu_texture_t *saved_envmap = g_context->show_envmap_blur ? probe->_->radiance_mipmaps->buffer[0] : g_context->saved_envmap;
	if (saved_envmap == NULL) {
		render_target_t *bt0 = any_map_get(render_path_render_targets, "baketex0");
		saved_envmap         = bt0 != NULL ? bt0->_image : NULL;
	}
	gpu_texture_t *sobol        = data_get_texture("bnoise_sobol.k");
	gpu_texture_t *scramble     = data_get_texture("bnoise_scramble.k");
	gpu_texture_t *rank         = data_get_texture("bnoise_rank.k");

	// Save context and mesh visibility
	tool_type_t    saved_tool   = g_context->tool;
	bake_type_t    saved_btype  = g_context->bake_type;
	mesh_object_t *saved_po     = g_context->paint_object;
	slot_layer_t  *saved_layer  = g_context->layer;
	bool           saved_merged = g_context->merged_object != NULL && g_context->merged_object->base->visible;
	bool          *saved_vis    = malloc((size_t)g_project->_->paint_objects->length * sizeof(bool));
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		saved_vis[i] = ((mesh_object_t *)g_project->_->paint_objects->buffer[i])->base->visible;
	}

	// Option B: one paint layer per baked map
	slot_layer_t *layer_nor    = (effective_mask & BAKE_MAP_NORMAL) ? bake_get_or_create_layer("Baked_Normal", BAKE_MAP_NORMAL, !full_bake) : NULL;
	slot_layer_t *layer_ao     = (effective_mask & BAKE_MAP_AO) ? bake_get_or_create_layer("Baked_AO", BAKE_MAP_AO, !full_bake) : NULL;
	slot_layer_t *layer_curv   = (effective_mask & BAKE_MAP_CURVATURE) ? bake_get_or_create_layer("Baked_Curvature", BAKE_MAP_CURVATURE, !full_bake) : NULL;
	slot_layer_t *layer_height = (effective_mask & BAKE_MAP_HEIGHT) ? bake_get_or_create_layer("Baked_Height", BAKE_MAP_HEIGHT, !full_bake) : NULL;
	slot_layer_t *layer_thick  = (effective_mask & BAKE_MAP_THICKNESS) ? bake_get_or_create_layer("Baked_Thickness", BAKE_MAP_THICKNESS, !full_bake) : NULL;
	slot_layer_t *layer_bent   = (effective_mask & BAKE_MAP_BENT_NORMAL) ? bake_get_or_create_layer("Baked_BentNormal", BAKE_MAP_BENT_NORMAL, !full_bake) : NULL;
	slot_layer_t *layer_objid  = (effective_mask & BAKE_MAP_OBJECTID) ? bake_get_or_create_layer("Baked_ObjectID", BAKE_MAP_OBJECTID, !full_bake) : NULL;
	slot_layer_t *layer_matid  = (effective_mask & BAKE_MAP_MATERIALID) ? bake_get_or_create_layer("Baked_MaterialID", BAKE_MAP_MATERIALID, !full_bake) : NULL;

	slot_layer_t *baked_layers[8] = {layer_nor, layer_ao, layer_curv, layer_height, layer_thick, layer_bent, layer_objid, layer_matid};
	if (full_bake) {
		for (i32 i = 0; i < 8; ++i) {
			if (baked_layers[i] != NULL) {
				slot_layer_clear(baked_layers[i], 0x00000000, NULL, 1.0f, layers_default_rough, 0.0f);
			}
		}
	}

	// Execute isolated per-group raytraced bake
	for (i32 i = 0; i < bake_groups->length; ++i) {
		if (!full_bake && i != bake_pending_group_idx) {
			continue;
		}
		bake_group_t *g = bake_groups->buffer[i];
		if ((full_bake && !g->enabled) || g->lp_uids->length == 0 || g->hp_uids->length == 0) {
			continue;
		}
		bake_exec_group(g, i, effective_mask, saved_envmap, sobol, scramble, rank, layer_nor, layer_ao, layer_curv, layer_height, layer_thick,
		                layer_bent, layer_objid, layer_matid);
		if (res_x >= 4096 || res_y >= 4096) {
			gpu_cleanup();
		}
	}

	// Restore scene visibility & context
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		((mesh_object_t *)g_project->_->paint_objects->buffer[i])->base->visible = saved_vis[i];
	}
	free(saved_vis);
	if (g_context->merged_object != NULL) {
		g_context->merged_object->base->visible = saved_merged;
	}
	g_context->tool         = saved_tool;
	g_context->bake_type    = saved_btype;
	g_context->paint_object = saved_po;

	// Guaranteed GPU UV padding across all baked layers
	render_target_t *baketex0 = any_map_get(render_path_render_targets, "baketex0");
	render_target_t *baketex1 = any_map_get(render_path_render_targets, "baketex1");
	render_target_t *baketex2 = any_map_get(render_path_render_targets, "baketex2");
	i32              pad_n    = quick_only ? 4 : ((res_x >= 4096 || res_y >= 4096) ? 12 : 8);
	if (baketex0 != NULL && baketex1 != NULL && baketex2 != NULL) {
		for (i32 i = 0; i < 8; ++i) {
			if (baked_layers[i] != NULL) {
				bake_pad_texture(baked_layers[i]->texpaint, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank,
				                 pad_n);
			}
		}
	}

	// Sync Normal -> texpaint_nor, AO -> texpaint_pack, and Height -> texpaint_pack.a from padded texpaint
	if (layer_nor != NULL) {
		bake_copy_full(layer_nor->texpaint_nor, layer_nor->texpaint);
	}
	if (layer_ao != NULL) {
		bake_copy_full(layer_ao->texpaint_pack, layer_ao->texpaint);
	}
	if (layer_height != NULL && baketex0 != NULL && baketex1 != NULL && baketex2 != NULL) {
		if (bake_load_rt_shader("raytrace_bake_proj")) {
			bake_run_proj(baketex0->_image, baketex1->_image, layer_height->texpaint, saved_envmap, sobol, scramble, rank, saved_envmap,
			              baketex2->_image, 4.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.0f);
			bake_copy_full(layer_height->texpaint_pack, baketex2->_image);
		}
	}

	if (!(!full_bake && bake_paint_mode != BAKE_PAINT_NORMAL && bake_auto_rebake)) {
		bake_invalidate_tlas();
	}
	bake_release_temp_targets();

	if (saved_layer == NULL || array_index_of(g_project->_->layers, saved_layer) < 0) {
		saved_layer = g_project->_->layers->length > 0 ? g_project->_->layers->buffer[0] : NULL;
	}
	g_context->layer = saved_layer;
	make_material_parse_mesh_material();
	make_material_parse_paint_material(false);
	render_path_raytrace_ready     = false;
	render_path_raytrace_is_bake   = false;
	g_context->layers_preview_dirty = true;
	g_context->ddirty               = 3;
	g_context->rtdirty              = 1;
	ui_dock_redraw(TAB_AREA_SIDEBAR0);

	if (was_gpu_in_use) {
		draw_begin(saved_draw_cur, false, 0);
	}
	console_info(string("Bake Groups: finished %d group(s).", active_count));
}

static void bake_groups_bake_all_ex(bool quick) {
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0) {
		console_info("Bake Groups: no groups defined.");
		return;
	}
	if (bake_pending) {
		return;
	}
	bake_pending           = true;
	bake_pending_quick     = quick;
	bake_pending_group_idx = -2;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
}

static void bake_groups_bake_group_ex(i32 index, bool quick) {
	bake_groups_validate();
	if (bake_groups == NULL || index < 0 || index >= bake_groups->length || bake_pending) {
		return;
	}
	bake_pending           = true;
	bake_pending_quick     = quick;
	bake_pending_group_idx = index;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
}

void bake_groups_bake_all(void) {
	bake_groups_bake_all_ex(false);
}

void bake_groups_bake_group(i32 index) {
	bake_groups_bake_group_ex(index, false);
}

// --- Cached clay mesh preview screenshots with tight AABB centering ---

static any_map_t     *bake_mesh_preview_map  = NULL;
static any_array_t   *bake_mesh_preview_list = NULL;
static gpu_texture_t *bake_preview_depth     = NULL;
static bool           bake_preview_warming   = false;

static void bake_groups_clear_previews(void) {
	if (bake_mesh_preview_list != NULL) {
		for (i32 i = 0; i < bake_mesh_preview_list->length; ++i) {
			gpu_delete_texture((gpu_texture_t *)bake_mesh_preview_list->buffer[i]);
		}
		bake_mesh_preview_list->length = 0;
	}
	if (bake_mesh_preview_map != NULL) {
		free(bake_mesh_preview_map);
		bake_mesh_preview_map = NULL;
	}
	bake_preview_warming = false;
}

static gpu_pipeline_t *bake_preview_get_pipe(mesh_data_t *data) {
	static gpu_pipeline_t *pipes[8] = {0};
	static i32             count    = 0;
	gpu_vertex_structure_t *st      = &data->_->structure;
	for (i32 i = 0; i < count; ++i) {
		gpu_vertex_structure_t *vs    = pipes[i]->input_layout;
		bool                    match = vs->size == st->size;
		for (i32 j = 0; match && j < vs->size; ++j) {
			match = vs->elements[j].data == st->elements[j].data;
		}
		if (match) {
			return pipes[i];
		}
	}
	if (count >= 8) {
		return NULL;
	}
	gpu_pipeline_t *pipe         = gpu_create_pipeline();
	pipe->vertex_shader          = sys_get_shader("bake_mesh_preview.vert");
	pipe->fragment_shader        = sys_get_shader("bake_mesh_preview.frag");
	gpu_vertex_structure_t *vs   = calloc(1, sizeof(gpu_vertex_structure_t));
	*vs                          = *st;
	pipe->input_layout           = vs;
	pipe->color_attachment_count = 1;
	pipe->color_attachment[0]    = GPU_TEXTURE_FORMAT_RGBA32;
	pipe->depth_write            = true;
	pipe->depth_mode             = GPU_COMPARE_MODE_LESS;
	pipe->cull_mode              = GPU_CULL_MODE_NONE;
	pipe->depth_attachment_bits  = 32;
	gpu_pipeline_compile(pipe);
	pipes[count++] = pipe;
	return pipe;
}

static void bake_calc_tight_world_aabb(mesh_object_t *po, vec4_t w_corners[8], vec4_t *out_wmin, vec4_t *out_wmax) {
	vertex_array_t *positions = mesh_data_get_vertex_array(po->data, "pos");
	const i16      *buf       = positions->values->buffer;
	i32             len       = positions->values->length;
	i16             min_x = 32767, min_y = 32767, min_z = 32767;
	i16             max_x = -32768, max_y = -32768, max_z = -32768;
	i32             i = 0;
#if defined(__SSE2__) || defined(_M_X64)
	__m128i vmin = _mm_set1_epi16(32767);
	__m128i vmax = _mm_set1_epi16(-32768);
	for (; i + 8 <= len; i += 8) {
		__m128i v = _mm_loadu_si128((const __m128i *)(buf + i));
		vmin      = _mm_min_epi16(vmin, v);
		vmax      = _mm_max_epi16(vmax, v);
	}
	i16 lo[8], hi[8];
	_mm_storeu_si128((__m128i *)lo, vmin);
	_mm_storeu_si128((__m128i *)hi, vmax);
	min_x = lo[0] < lo[4] ? lo[0] : lo[4];
	min_y = lo[1] < lo[5] ? lo[1] : lo[5];
	min_z = lo[2] < lo[6] ? lo[2] : lo[6];
	max_x = hi[0] > hi[4] ? hi[0] : hi[4];
	max_y = hi[1] > hi[5] ? hi[1] : hi[5];
	max_z = hi[2] > hi[6] ? hi[2] : hi[6];
#endif
	for (; i + 3 < len; i += 4) {
		if (buf[i] < min_x) min_x = buf[i];
		if (buf[i] > max_x) max_x = buf[i];
		if (buf[i + 1] < min_y) min_y = buf[i + 1];
		if (buf[i + 1] > max_y) max_y = buf[i + 1];
		if (buf[i + 2] < min_z) min_z = buf[i + 2];
		if (buf[i + 2] > max_z) max_z = buf[i + 2];
	}

	f32    sc   = po->data->scale_pos / 32767.0f;
	vec4_t lmin = {min_x * sc, min_y * sc, min_z * sc, 1.0f};
	vec4_t lmax = {max_x * sc, max_y * sc, max_z * sc, 1.0f};

	transform_update(po->base->transform);
	mat4_t world = po->base->transform->world;
	vec4_t wmin  = {FLT_MAX, FLT_MAX, FLT_MAX, 0.0f};
	vec4_t wmax  = {-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f};
	for (i32 k = 0; k < 8; ++k) {
		vec4_t lc    = {(k & 1) ? lmax.x : lmin.x, (k & 2) ? lmax.y : lmin.y, (k & 4) ? lmax.z : lmin.z, 1.0f};
		vec4_t wc    = vec4_apply_mat4(lc, world);
		w_corners[k] = wc;
		if (wc.x < wmin.x) wmin.x = wc.x;
		if (wc.y < wmin.y) wmin.y = wc.y;
		if (wc.z < wmin.z) wmin.z = wc.z;
		if (wc.x > wmax.x) wmax.x = wc.x;
		if (wc.y > wmax.y) wmax.y = wc.y;
		if (wc.z > wmax.z) wmax.z = wc.z;
	}
	*out_wmin = wmin;
	*out_wmax = wmax;
}

static gpu_texture_t *bake_render_mesh_preview(mesh_object_t *po) {
	if (!bake_groups_is_valid_mesh(po)) {
		return NULL;
	}
	gpu_pipeline_t *pipe = bake_preview_get_pipe(po->data);
	if (pipe == NULL) {
		return NULL;
	}
	if (bake_preview_depth == NULL) {
		bake_preview_depth = gpu_create_render_target(200, 200, GPU_TEXTURE_FORMAT_D32);
	}

	// Fixed 3/4 preview camera VP
	mat4_t cam_m = {0.914628634f, 0.404295024f,  0.000007410f, 0.0f, -0.003264803f, 0.007367569f, 0.999967534f, 0.0f,
	                0.404281837f, -0.914598952f, 0.008058533f, 0.0f, 0.465998805f,  -1.068751719f, 0.015935683f, 1.0f};
	quat_t q     = quat_from_axis_angle(vec4_norm(mat4_right(cam_m)), -0.45f);
	vec4_t loc   = vec4_apply_quat(mat4_get_loc(cam_m), q);
	quat_t rot   = quat_mult(q, quat_from_mat(cam_m));
	cam_m        = mat4_compose(loc, rot, (vec4_t){1.0f, 1.0f, 1.0f, 1.0f});
	mat4_t view  = mat4_inv(cam_m);
	mat4_t proj  = mat4_persp(0.4f, 1.0f, 0.05f, 10.0f);
	mat4_t vp    = mat4_mult_mat(view, proj);

	vec4_t w_corners[8];
	vec4_t wmin, wmax;
	bake_calc_tight_world_aabb(po, w_corners, &wmin, &wmax);

	vec4_t center = {(wmin.x + wmax.x) * 0.5f, (wmin.y + wmax.y) * 0.5f, (wmin.z + wmax.z) * 0.5f, 0.0f};
	f32    diag   = vec4_len((vec4_t){wmax.x - wmin.x, wmax.y - wmin.y, wmax.z - wmin.z, 0.0f});
	f32    s      = 0.7f / fmaxf(diag, 0.0001f);
	for (i32 iter = 0; iter < 4; ++iter) {
		f32 extent = 0.0f;
		for (i32 k = 0; k < 8; ++k) {
			vec4_t pt = {(w_corners[k].x - center.x) * s, (w_corners[k].y - center.y) * s, (w_corners[k].z - center.z) * s, 1.0f};
			vec4_t c  = vec4_apply_mat4(pt, vp);
			f32    w  = fmaxf(fabsf(c.w), 0.0001f);
			f32    ex = fmaxf(fabsf(c.x / w), fabsf(c.y / w));
			if (ex > extent) extent = ex;
		}
		s *= 0.80f / fmaxf(extent, 0.0001f);
	}

	mat4_t norm_m = mat4_identity();
	norm_m.m[0]   = s;
	norm_m.m[5]   = s;
	norm_m.m[10]  = s;
	norm_m.m[12]  = -center.x * s;
	norm_m.m[13]  = -center.y * s;
	norm_m.m[14]  = -center.z * s;

	mat4_t w_norm = mat4_mult_mat(po->base->transform->world_unpack, norm_m);
	mat4_t wvp    = mat4_mult_mat(w_norm, vp);

	gpu_texture_t *tex = gpu_create_render_target(200, 200, GPU_TEXTURE_FORMAT_RGBA32);
	_gpu_begin(tex, NULL, bake_preview_depth, GPU_CLEAR_COLOR | GPU_CLEAR_DEPTH, 0xff1a1a1a, 1.0f);
	gpu_set_pipeline(pipe);
	gpu_set_mat4(0, wvp);
	gpu_set_mat4(64, w_norm);
	gpu_set_vertex_buffer(po->data->_->vertex_buffer);
	gpu_set_index_buffer(po->data->_->index_buffer);
	gpu_draw();
	gpu_end();

	if (bake_mesh_preview_map == NULL) {
		bake_mesh_preview_map = any_map_create();
	}
	if (bake_mesh_preview_list == NULL) {
		bake_mesh_preview_list = any_array_create(0);
	}
	any_map_set(bake_mesh_preview_map, string_copy(i32_to_string(po->base->uid)), tex);
	any_array_push(bake_mesh_preview_list, tex);
	return tex;
}

gpu_texture_t *bake_groups_get_mesh_preview(mesh_object_t *po) {
	if (po == NULL || bake_mesh_preview_map == NULL) {
		return NULL;
	}
	return any_map_get(bake_mesh_preview_map, i32_to_string(po->base->uid));
}

static void bake_warm_one_preview_next_frame(void *_) {
	bake_preview_warming = false;
	if (g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bool more = false;
	bool rendered_one = false;
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (!bake_groups_is_valid_mesh(po) || bake_groups_get_mesh_preview(po) != NULL) {
			continue;
		}
		if (!rendered_one) {
			bake_render_mesh_preview(po);
			rendered_one = true;
		}
		else {
			more = true;
			break;
		}
	}
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
	if (more) {
		bake_preview_warming = true;
		sys_notify_on_next_frame(&bake_warm_one_preview_next_frame, NULL);
	}
}

void bake_groups_warm_mesh_previews(void) {
	if (bake_preview_warming || g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		if (bake_groups_is_valid_mesh(po) && bake_groups_get_mesh_preview(po) == NULL) {
			bake_preview_warming = true;
			sys_notify_on_next_frame(&bake_warm_one_preview_next_frame, NULL);
			return;
		}
	}
}

// --- Stage 3: Skew & Offset Control Layers, Auto-Rebake & 3D Previews ---

static slot_layer_t *bake_find_valid_parent_layer(void) {
	if (g_project == NULL || g_project->_ == NULL || g_project->_->layers == NULL) {
		return NULL;
	}
	for (i32 i = 0; i < g_project->_->layers->length; ++i) {
		slot_layer_t *l = g_project->_->layers->buffer[i];
		if (slot_layer_is_layer(l)) {
			return l;
		}
	}
	return g_project->_->layers->length > 0 ? g_project->_->layers->buffer[0] : NULL;
}

static void bake_resize_control_layer_if_needed(slot_layer_t *l, i32 res_x, i32 res_y) {
	if (l == NULL || l->texpaint == NULL) {
		return;
	}
	if (l->texpaint->width == res_x && l->texpaint->height == res_y) {
		return;
	}
	render_target_t *rt = any_map_get(render_path_render_targets, string_tmp("texpaint%s", l->ext));
	if (rt == NULL) {
		return;
	}
	gpu_texture_t *old_tex   = l->texpaint;
	gpu_texture_t *new_tex   = gpu_create_render_target(res_x, res_y, old_tex->format);
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bake_copy_full(new_tex, old_tex);
	rt->width   = res_x;
	rt->height  = res_y;
	rt->_image  = new_tex;
	l->texpaint = new_tex;
	gpu_delete_texture(old_tex);
	gpu_execute_and_wait();
	gpu_cleanup();
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

static slot_layer_t *bake_ensure_control_layer(bake_paint_mode_t mode) {
	if (mode != BAKE_PAINT_SKEW && mode != BAKE_PAINT_OFFSET) {
		return NULL;
	}
	slot_layer_t **slot    = mode == BAKE_PAINT_SKEW ? &bake_skew_layer : &bake_offset_layer;
	i32            id      = mode == BAKE_PAINT_SKEW ? BAKE_SKEW_LAYER_ID : BAKE_OFFSET_LAYER_ID;
	const char    *ext     = mode == BAKE_PAINT_SKEW ? "-101" : "-102";
	i32            def_col = mode == BAKE_PAINT_SKEW ? 0xff000000 : 0xff808080;
	i32            res_x   = config_get_texture_res_x();
	i32            res_y   = config_get_texture_res_y();
	slot_layer_t  *parent  = bake_find_valid_parent_layer();

	if (*slot == NULL) {
		slot_layer_t *l = slot_layer_create((char *)ext, LAYER_SLOT_TYPE_MASK, parent);
		if (l == NULL) {
			return NULL;
		}
		l->id                    = id;
		l->name                  = string_copy(mode == BAKE_PAINT_SKEW ? "_bake_skew" : "_bake_offset");
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		slot_layer_clear(l, def_col, NULL, 1.0f, 0.0f, 0.0f);
		if (in_use) {
			draw_begin(saved_cur, false, 0);
		}
		*slot = l;
	}
	else {
		(*slot)->parent = parent;
		bake_resize_control_layer_if_needed(*slot, res_x, res_y);
	}
	return *slot;
}

static void bake_groups_destroy_control_layers(void) {
	if (bake_skew_layer != NULL) {
		slot_layer_unload(bake_skew_layer);
		free(bake_skew_layer);
		bake_skew_layer = NULL;
	}
	if (bake_offset_layer != NULL) {
		slot_layer_unload(bake_offset_layer);
		free(bake_offset_layer);
		bake_offset_layer = NULL;
	}
}

slot_layer_t *bake_groups_get_control_layer(void) {
	if (bake_paint_mode == BAKE_PAINT_SKEW) {
		return bake_ensure_control_layer(BAKE_PAINT_SKEW);
	}
	if (bake_paint_mode == BAKE_PAINT_OFFSET) {
		return bake_ensure_control_layer(BAKE_PAINT_OFFSET);
	}
	return NULL;
}

slot_layer_t *bake_groups_layer_from_history_id(i32 id) {
	if (id == BAKE_SKEW_LAYER_ID) {
		return bake_ensure_control_layer(BAKE_PAINT_SKEW);
	}
	if (id == BAKE_OFFSET_LAYER_ID) {
		return bake_ensure_control_layer(BAKE_PAINT_OFFSET);
	}
	return NULL;
}

gpu_texture_t *bake_groups_get_skew_map(void) {
	if (bake_skew_layer != NULL) {
		bake_resize_control_layer_if_needed(bake_skew_layer, config_get_texture_res_x(), config_get_texture_res_y());
		return bake_skew_layer->texpaint;
	}
	return NULL;
}

gpu_texture_t *bake_groups_get_offset_map(void) {
	if (bake_offset_layer != NULL) {
		bake_resize_control_layer_if_needed(bake_offset_layer, config_get_texture_res_x(), config_get_texture_res_y());
		return bake_offset_layer->texpaint;
	}
	return NULL;
}

gpu_texture_t *bake_groups_get_active_control_map(void) {
	if (bake_paint_mode == BAKE_PAINT_SKEW) {
		return bake_ensure_control_layer(BAKE_PAINT_SKEW)->texpaint;
	}
	if (bake_paint_mode == BAKE_PAINT_OFFSET) {
		return bake_ensure_control_layer(BAKE_PAINT_OFFSET)->texpaint;
	}
	return NULL;
}

void bake_groups_set_paint_mode(bake_paint_mode_t mode) {
	if (bake_paint_mode == mode) {
		return;
	}
	bake_paint_mode = mode;
	if (mode == BAKE_PAINT_SKEW) {
		bake_sync_hp_visibility();
		bake_ensure_control_layer(BAKE_PAINT_SKEW);
		bake_paint_value = 1.0f;
		if (g_context->tool == TOOL_TYPE_BAKE) {
			context_select_tool(TOOL_TYPE_BRUSH);
		}
	}
	else if (mode == BAKE_PAINT_OFFSET) {
		bake_sync_hp_visibility();
		bake_ensure_control_layer(BAKE_PAINT_OFFSET);
		bake_paint_value = 0.15f;
		if (g_context->tool == TOOL_TYPE_BAKE) {
			context_select_tool(TOOL_TYPE_BRUSH);
		}
	}
	else {
		bake_invalidate_tlas();
	}
	make_material_parse_paint_material(false);
	make_material_parse_mesh_material();
	g_context->ddirty = 2;
	if (ui_view2d_show) {
		ui_view2d_hwnd->redraws = 2;
	}
}

void bake_groups_reset_skew(void) {
	if (bake_skew_layer != NULL) {
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		if (bake_paint_mode != BAKE_PAINT_SKEW) {
			slot_layer_unload(bake_skew_layer);
			free(bake_skew_layer);
			bake_skew_layer = NULL;
			gpu_execute_and_wait();
			gpu_cleanup();
		}
		else {
			bake_resize_control_layer_if_needed(bake_skew_layer, config_get_texture_res_x(), config_get_texture_res_y());
			slot_layer_clear(bake_skew_layer, 0xff000000, NULL, 1.0f, 0.0f, 0.0f);
		}
		if (in_use) {
			draw_begin(saved_cur, false, 0);
		}
	}
	g_context->ddirty = 2;
	if (ui_view2d_show) {
		ui_view2d_hwnd->redraws = 2;
	}
	if (bake_auto_rebake && bake_groups != NULL && bake_groups->length > 0 && !bake_pending) {
		bake_groups_bake_all_ex(bake_quick_auto_rebake);
	}
}

void bake_groups_reset_offset(void) {
	if (bake_offset_layer != NULL) {
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		if (bake_paint_mode != BAKE_PAINT_OFFSET) {
			slot_layer_unload(bake_offset_layer);
			free(bake_offset_layer);
			bake_offset_layer = NULL;
			gpu_execute_and_wait();
			gpu_cleanup();
		}
		else {
			bake_resize_control_layer_if_needed(bake_offset_layer, config_get_texture_res_x(), config_get_texture_res_y());
			slot_layer_clear(bake_offset_layer, 0xff808080, NULL, 1.0f, 0.0f, 0.0f);
		}
		if (in_use) {
			draw_begin(saved_cur, false, 0);
		}
	}
	g_context->ddirty = 2;
	if (ui_view2d_show) {
		ui_view2d_hwnd->redraws = 2;
	}
	if (bake_auto_rebake && bake_groups != NULL && bake_groups->length > 0 && !bake_pending) {
		bake_groups_bake_all_ex(bake_quick_auto_rebake);
	}
}

static bool bake_stroke_dirty    = false;
static bool bake_stroke_was_2d   = false;
static i32  bake_stroke_gi_start = -1;
static f32  bake_stroke_last_vx  = 0.0f;
static f32  bake_stroke_last_vy  = 0.0f;

static i32 bake_pick_lp_group_at(f32 vx, f32 vy) {
	if (bake_groups == NULL || scene_camera == NULL) {
		return -1;
	}
	ray_t *ray = raycast_get_ray(vx, vy, scene_camera);
	if (ray == NULL) {
		return -1;
	}
	i32 best_gi = -1;
	f32 min_d   = FLT_MAX;
	for (i32 gi = 0; gi < bake_groups->length; ++gi) {
		bake_group_t *g = bake_groups->buffer[gi];
		if (!g->enabled || g->hp_uids->length == 0) {
			continue;
		}
		for (i32 li = 0; li < g->lp_uids->length; ++li) {
			mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
			if (!bake_groups_is_valid_mesh(lp)) {
				continue;
			}
			vertex_array_t *pva = mesh_data_get_vertex_array(lp->data, "pos");
			if (pva == NULL || lp->data->index_array == NULL || lp->data->index_array->length < 3) {
				continue;
			}
			lp->base->transform->scale_world = lp->data->scale_pos;
			transform_build_matrix(lp->base->transform);
			mat4_t      m    = lp->base->transform->world_unpack;
			const i16  *va0  = pva->values->buffer;
			const u32  *inda = lp->data->index_array->buffer;
			i32         ilen = lp->data->index_array->length;
			for (i32 i = 0; i + 2 < ilen; i += 3) {
				vec4_t p[3];
				for (i32 k = 0; k < 3; ++k) {
					i32 v = (i32)inda[i + k] * 4;
					p[k]  = vec4_apply_mat4((vec4_t){va0[v] / 32767.0f, va0[v + 1] / 32767.0f, va0[v + 2] / 32767.0f, 1.0f}, m);
				}
				vec4_t hit = ray_intersect_triangle(ray, p[0], p[1], p[2], false);
				if (isnan(hit.x)) {
					continue;
				}
				f32 d = vec4_dist(hit, ray->origin);
				if (d < min_d) {
					min_d   = d;
					best_gi = gi;
				}
			}
		}
	}
	free(ray);
	return best_gi;
}

static i32 bake_count_ready_groups(i32 *first_idx) {
	i32 cnt = 0;
	if (first_idx != NULL) {
		*first_idx = -1;
	}
	if (bake_groups == NULL) {
		return 0;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		if (g->enabled && g->lp_uids->length > 0 && g->hp_uids->length > 0) {
			if (cnt == 0 && first_idx != NULL) {
				*first_idx = i;
			}
			cnt++;
		}
	}
	return cnt;
}

static void bake_groups_stroke_end_next_frame(void *_) {
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0 || bake_pending) {
		return;
	}
	i32 only_idx    = -1;
	i32 ready_count = bake_count_ready_groups(&only_idx);
	if (ready_count == 0) {
		return;
	}
	i32 gi = -1;
	if (ready_count == 1) {
		gi = only_idx;
	}
	else if (!bake_stroke_was_2d) {
		i32 gi_end = bake_pick_lp_group_at(bake_stroke_last_vx, bake_stroke_last_vy);
		if (bake_stroke_gi_start >= 0 && (gi_end < 0 || gi_end == bake_stroke_gi_start)) {
			gi = bake_stroke_gi_start;
		}
		else if (bake_stroke_gi_start < 0 && gi_end >= 0) {
			gi = gi_end;
		}
	}
	if (gi >= 0) {
		bake_group_active = gi;
		bake_groups_bake_group_ex(gi, bake_quick_auto_rebake);
	}
	else {
		bake_groups_bake_all_ex(bake_quick_auto_rebake);
	}
}

void bake_groups_mark_stroke_dirty(bool is_2d) {
	if (!bake_stroke_dirty) {
		bake_stroke_dirty    = true;
		bake_stroke_was_2d   = is_2d;
		bake_stroke_gi_start = is_2d ? -1 : bake_pick_lp_group_at(mouse_view_x(), mouse_view_y());
	}
	else if (is_2d) {
		bake_stroke_was_2d = true;
	}
	bake_stroke_last_vx = mouse_view_x();
	bake_stroke_last_vy = mouse_view_y();
}

void bake_groups_update(void) {
	if (bake_stroke_dirty && !(mouse_down("left") || pen_down("tip"))) {
		bake_stroke_dirty = false;
		if (bake_auto_rebake && bake_groups != NULL && bake_groups->length > 0 && !bake_pending) {
			sys_notify_on_next_frame(&bake_groups_stroke_end_next_frame, NULL);
		}
	}
}

static i32 bake_find_group_for_mesh(mesh_object_t *po) {
	if (po == NULL || bake_groups == NULL) {
		return -1;
	}
	i32 uid = po->base->uid;
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_t *g = bake_groups->buffer[i];
		if (g->enabled && g->hp_uids->length > 0 && i32_array_index_of(g->lp_uids, uid) >= 0) {
			return i;
		}
	}
	return -1;
}

void bake_groups_on_control_map_changed(i32 object_index) {
	if (!bake_auto_rebake || bake_groups == NULL || bake_groups->length == 0 || bake_pending) {
		return;
	}
	i32 gi = -1;
	if (g_project != NULL && g_project->_ != NULL && g_project->_->paint_objects != NULL && object_index >= 0 &&
	    object_index < g_project->_->paint_objects->length) {
		gi = bake_find_group_for_mesh(g_project->_->paint_objects->buffer[object_index]);
	}
	if (gi >= 0) {
		bake_group_active = gi;
		bake_groups_bake_group_ex(gi, bake_quick_auto_rebake);
	}
	else {
		bake_groups_bake_all_ex(bake_quick_auto_rebake);
	}
}

void bake_groups_draw_3d_previews(void) {
	if ((!bake_show_cage && !bake_show_skew) || bake_groups == NULL || bake_groups->length == 0 || base_player || g_context->capturing_screenshot) {
		return;
	}

	static gpu_pipeline_t *_cage_pipe      = NULL;
	static i32             _cage_w_loc     = 0;
	static i32             _cage_n_loc     = 0;
	static i32             _cage_vp_loc    = 0;
	static i32             _cage_par_loc   = 0;
	static i32             _cage_eye_loc   = 0;

	static gpu_pipeline_t *_skew_pipe      = NULL;
	static i32             _skew_w_loc     = 0;
	static i32             _skew_n_loc     = 0;
	static i32             _skew_vp_loc    = 0;
	static i32             _skew_par_loc   = 0;
	static i32             _skew_eye_loc   = 0;

	if (_cage_pipe == NULL) {
		gpu_vertex_structure_t *vs = calloc(1, sizeof(gpu_vertex_structure_t));
		*vs                        = bake_fixed_gbuffer_vs();
		_cage_pipe                 = gpu_create_pipeline();
		_cage_pipe->input_layout   = vs;
		_cage_pipe->vertex_shader  = sys_get_shader("bake_cage_preview.vert");
		_cage_pipe->fragment_shader = sys_get_shader("bake_cage_preview.frag");
		_cage_pipe->depth_write    = false;
		_cage_pipe->depth_mode     = GPU_COMPARE_MODE_LESS;
		_cage_pipe->cull_mode      = GPU_CULL_MODE_CLOCKWISE;
		_cage_pipe->blend_source            = GPU_BLEND_SOURCE_ALPHA;
		_cage_pipe->blend_destination       = GPU_BLEND_INV_SOURCE_ALPHA;
		_cage_pipe->alpha_blend_source      = GPU_BLEND_ZERO;
		_cage_pipe->alpha_blend_destination = GPU_BLEND_ONE;
		_cage_pipe->color_attachment_count  = 1;
		_cage_pipe->color_attachment[0]     = GPU_TEXTURE_FORMAT_RGBA64;
		_cage_pipe->depth_attachment_bits   = 32;
		gpu_pipeline_compile(_cage_pipe);
		pipes_offset  = 0;
		_cage_w_loc   = pipes_get_constant_location("float4x4");
		_cage_n_loc   = pipes_get_constant_location("float4x4");
		_cage_vp_loc  = pipes_get_constant_location("float4x4");
		_cage_par_loc = pipes_get_constant_location("float4");
		_cage_eye_loc = pipes_get_constant_location("float4");
	}

	if (_skew_pipe == NULL) {
		gpu_vertex_structure_t *vs = calloc(1, sizeof(gpu_vertex_structure_t));
		gpu_vertex_structure_add(vs, "pos", GPU_VERTEX_DATA_F32_4X);
		gpu_vertex_structure_add(vs, "anor", GPU_VERTEX_DATA_F32_4X);
		gpu_vertex_structure_add(vs, "fnor", GPU_VERTEX_DATA_F32_4X);
		gpu_vertex_structure_add(vs, "tex", GPU_VERTEX_DATA_F32_2X);
		_skew_pipe                 = gpu_create_pipeline();
		_skew_pipe->input_layout   = vs;
		_skew_pipe->vertex_shader  = sys_get_shader("bake_skew_preview.vert");
		_skew_pipe->fragment_shader = sys_get_shader("bake_skew_preview.frag");
		_skew_pipe->depth_write    = false;
		_skew_pipe->depth_mode     = GPU_COMPARE_MODE_LESS;
		_skew_pipe->cull_mode      = GPU_CULL_MODE_NONE;
		_skew_pipe->blend_source            = GPU_BLEND_SOURCE_ALPHA;
		_skew_pipe->blend_destination       = GPU_BLEND_INV_SOURCE_ALPHA;
		_skew_pipe->alpha_blend_source      = GPU_BLEND_ZERO;
		_skew_pipe->alpha_blend_destination = GPU_BLEND_ONE;
		_skew_pipe->color_attachment_count  = 1;
		_skew_pipe->color_attachment[0]     = GPU_TEXTURE_FORMAT_RGBA64;
		_skew_pipe->depth_attachment_bits   = 32;
		gpu_pipeline_compile(_skew_pipe);
		pipes_offset  = 0;
		_skew_w_loc   = pipes_get_constant_location("float4x4");
		_skew_n_loc   = pipes_get_constant_location("float4x4");
		_skew_vp_loc  = pipes_get_constant_location("float4x4");
		_skew_par_loc = pipes_get_constant_location("float4");
		_skew_eye_loc = pipes_get_constant_location("float4");
	}

	render_target_t *eb       = any_map_get(render_path_render_targets, "empty_black");
	gpu_texture_t   *dummy    = eb != NULL ? eb->_image : NULL;
	gpu_texture_t   *skew_tex = bake_groups_get_skew_map();
	gpu_texture_t   *off_tex  = bake_groups_get_offset_map();
	vec4_t           eye      = mat4_get_loc(scene_camera->base->transform->world);
	bool             saved_vt = gpu_vertex_textures;
	gpu_vertex_textures       = true;

	if (bake_show_cage && dummy != NULL) {
		gpu_set_pipeline(_cage_pipe);
		gpu_set_texture(0, off_tex != NULL ? off_tex : dummy);
		for (i32 gi = 0; gi < bake_groups->length; ++gi) {
			bake_group_t *g = bake_groups->buffer[gi];
			if (!g->enabled) {
				continue;
			}
			f32 roff = g->use_custom_ray_params ? g->ray_offset : bake_global_ray_offset;
			for (i32 li = 0; li < g->lp_uids->length; ++li) {
				mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
				if (!bake_groups_is_valid_mesh(lp)) {
					continue;
				}
				bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, true, false, 1.0f);
				if (geo == NULL || geo->cage_vb == NULL || geo->flat_ib == NULL) {
					continue;
				}
				lp->base->transform->scale_world = lp->data->scale_pos;
				transform_build_matrix(lp->base->transform);
				mat4_t nmat = mat4_transpose(mat4_inv(lp->base->transform->world));

				gpu_set_mat4(_cage_w_loc, lp->base->transform->world_unpack);
				gpu_set_mat4(_cage_n_loc, nmat);
				gpu_set_mat4(_cage_vp_loc, scene_camera->vp);
				gpu_set_float4(_cage_par_loc, roff, off_tex != NULL ? 1.0f : 0.0f, bake_cage_opacity, 0.0f);
				gpu_set_float4(_cage_eye_loc, eye.x, eye.y, eye.z, 1.0f);
				gpu_set_vertex_buffer(geo->cage_vb);
				gpu_set_index_buffer(geo->flat_ib);
				gpu_draw();
			}
		}
	}

	if (bake_show_skew && dummy != NULL) {
		gpu_set_pipeline(_skew_pipe);
		gpu_set_texture(0, skew_tex != NULL ? skew_tex : dummy);
		gpu_set_texture(1, off_tex != NULL ? off_tex : dummy);
		f32 dist         = math_max(camera_distance(), 0.05f);
		f32 nwidth       = dist * 0.00048f;
		f32 scene_diag   = bake_compute_scene_lp_diag();
		f32 desired_cell = fmaxf(scene_diag * 0.0026f, 0.001f);
		for (i32 gi = 0; gi < bake_groups->length; ++gi) {
			bake_group_t *g = bake_groups->buffer[gi];
			if (!g->enabled) {
				continue;
			}
			f32 roff = g->use_custom_ray_params ? g->ray_offset : bake_global_ray_offset;
			for (i32 li = 0; li < g->lp_uids->length; ++li) {
				mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
				if (!bake_groups_is_valid_mesh(lp)) {
					continue;
				}
				bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, false, true, desired_cell);
				if (geo == NULL || geo->skew_needles_vb == NULL || geo->skew_needles_ib == NULL || geo->skew_needles_ib->count == 0) {
					continue;
				}
				lp->base->transform->scale_world = lp->data->scale_pos;
				transform_build_matrix(lp->base->transform);
				mat4_t nmat = mat4_transpose(mat4_inv(lp->base->transform->world));

				gpu_set_mat4(_skew_w_loc, lp->base->transform->world_unpack);
				gpu_set_mat4(_skew_n_loc, nmat);
				gpu_set_mat4(_skew_vp_loc, scene_camera->vp);
				gpu_set_float4(_skew_par_loc, roff, skew_tex != NULL ? 1.0f : 0.0f, off_tex != NULL ? 1.0f : 0.0f, nwidth);
				gpu_set_float4(_skew_eye_loc, eye.x, eye.y, eye.z, bake_skew_preview_scale);
				gpu_set_vertex_buffer(geo->skew_needles_vb);
				gpu_set_index_buffer(geo->skew_needles_ib);
				gpu_draw();
			}
		}
	}

	gpu_vertex_textures = saved_vt;
}
