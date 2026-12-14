
#include "global.h"
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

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
f32               bake_skew_opacity        = 0.70f;
f32               bake_paint_value         = 1.0f;
char              bake_output_dir[512]     = {0};
bool              bake_keep_normal_layer   = false;

static slot_layer_t  *bake_skew_layer            = NULL;
static slot_layer_t  *bake_offset_layer          = NULL;
static gpu_texture_t *bake_normal_preview_rt     = NULL;
static bool           bake_normal_dirty_for_disk = false;
static u64            bake_normal_dirty_mask     = 0;
static bool           bake_tab_active            = false;

#define BAKE_CTRL_UNDO_MAX_RES   2048
#define BAKE_CTRL_UNDO_MAX_SLOTS 128

typedef struct {
	u8 *r8;
	i32 w;
	i32 h;
} bake_ctrl_undo_slot_t;

static bake_ctrl_undo_slot_t bake_ctrl_undo_ring[BAKE_CTRL_UNDO_MAX_SLOTS];
static gpu_texture_t        *bake_ctrl_undo_rt = NULL;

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
static void bake_ctrl_undo_clear(bool clear_ring);
static void bake_release_temp_targets(void);
static void bake_groups_reset_stroke_tracking(void);
static void bake_refresh_fill_layers_for_mask(u32 updated_mask);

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
	bool need_shader_reset     = (bake_paint_mode != BAKE_PAINT_NORMAL || bake_show_overlay);
	bake_paint_mode            = BAKE_PAINT_NORMAL;
	bake_show_skew             = false;
	bake_show_cage             = false;
	bake_show_overlay          = false;
	bake_keep_normal_layer     = false;
	bake_normal_dirty_for_disk = false;
	bake_normal_dirty_mask     = 0;
	bake_tab_active            = false;
	bake_groups_reset_stroke_tracking();

	bake_groups_clear_previews();
	bake_groups_clear_geo_cache();
	bake_groups_destroy_control_layers();
	bake_ctrl_undo_clear(true);
	if (bake_normal_preview_rt != NULL) {
		gpu_execute_and_wait();
		gpu_delete_texture(bake_normal_preview_rt);
		bake_normal_preview_rt = NULL;
	}
	bake_invalidate_tlas();
	bake_release_temp_targets();
	if (bake_groups != NULL) {
		for (i32 i = 0; i < bake_groups->length; ++i) {
			bake_group_destroy(bake_groups->buffer[i]);
		}
		bake_groups->length = 0;
		bake_group_active   = -1;
	}
	if (need_shader_reset && g_project != NULL && g_project->_ != NULL && g_project->_->materials != NULL && g_project->_->materials->length > 0 &&
	    g_project->_->layers != NULL && g_project->_->layers->length > 0) {
		make_material_parse_paint_material(false);
		make_material_parse_mesh_material();
		g_context->ddirty = 2;
		if (ui_view2d_show) {
			ui_view2d_hwnd->redraws = 2;
		}
	}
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
			bake_group_t *g     = bake_groups->buffer[j];
			char         *g_low = to_lower_case(g->name);
			i32           g_len = string_length(g_low);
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

static bool bake_pending             = false;
static bool bake_pending_quick       = false;
static bool bake_pending_only_normal = false;
static bool bake_pending_full        = false;
static u64  bake_pending_group_mask  = 0;

static gpu_pipeline_t *bake_get_blend_pipe(gpu_texture_format_t fmt) {
	static gpu_pipeline_t *pipes[4] = {0};
	i32                    idx      = fmt == GPU_TEXTURE_FORMAT_RGBA32 ? 0 : fmt == GPU_TEXTURE_FORMAT_RGBA64 ? 1 : fmt == GPU_TEXTURE_FORMAT_RGBA128 ? 2 : 3;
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

#define BAKE_TILE_MAX  2048
#define BAKE_TILE_HALO 8

typedef struct bake_tile {
	i32 px0;
	i32 py0;
	i32 tile_w;
	i32 tile_h;
	i32 core_x;
	i32 core_y;
	i32 core_w;
	i32 core_h;
	i32 lx0;
	i32 ly0;
	i32 full_w;
	i32 full_h;
} bake_tile_t;

static bake_tile_t bake_make_tile(i32 tx, i32 ty, i32 full_w, i32 full_h, i32 tile_w, i32 tile_h) {
	bake_tile_t t;
	t.full_w  = full_w;
	t.full_h  = full_h;
	t.tile_w  = tile_w;
	t.tile_h  = tile_h;
	t.core_x  = tx * BAKE_TILE_MAX;
	t.core_y  = ty * BAKE_TILE_MAX;
	i32 rem_w = full_w - t.core_x;
	i32 rem_h = full_h - t.core_y;
	t.core_w  = rem_w < BAKE_TILE_MAX ? rem_w : BAKE_TILE_MAX;
	t.core_h  = rem_h < BAKE_TILE_MAX ? rem_h : BAKE_TILE_MAX;
	i32 px0   = t.core_x - (full_w > tile_w ? BAKE_TILE_HALO : 0);
	i32 py0   = t.core_y - (full_h > tile_h ? BAKE_TILE_HALO : 0);
	if (px0 < 0) {
		px0 = 0;
	}
	if (py0 < 0) {
		py0 = 0;
	}
	if (px0 > full_w - tile_w) {
		px0 = full_w - tile_w;
	}
	if (py0 > full_h - tile_h) {
		py0 = full_h - tile_h;
	}
	t.px0 = px0;
	t.py0 = py0;
	t.lx0 = t.core_x - px0;
	t.ly0 = t.core_y - py0;
	return t;
}

static void bake_composite_masked_sub(gpu_texture_t *dst, gpu_texture_t *src, i32 sx, i32 sy, i32 sw, i32 sh, i32 dx, i32 dy) {
	draw_begin(dst, false, 0);
	draw_set_pipeline(bake_get_blend_pipe(dst->format));
	draw_scaled_sub_image(src, (f32)sx, (f32)sy, (f32)sw, (f32)sh, (f32)dx, (f32)dy, (f32)sw, (f32)sh);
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

static void bake_copy_sub(gpu_texture_t *dst, gpu_texture_t *src, i32 sx, i32 sy, i32 sw, i32 sh, i32 dx, i32 dy, bool clear_dst) {
	draw_begin(dst, clear_dst, 0x00000000);
	draw_set_pipeline(dst->format == GPU_TEXTURE_FORMAT_RGBA64 ? pipes_copy64 : pipes_copy);
	draw_scaled_sub_image(src, (f32)sx, (f32)sy, (f32)sw, (f32)sh, (f32)dx, (f32)dy, (f32)sw, (f32)sh);
	draw_set_pipeline(NULL);
	draw_end();
}

typedef struct bake_mesh_geo {
	mesh_data_t  *md;
	i32           vert_count;
	i32           idx_count;
	f32           scale_pos;
	f32           local_area;
	f32           world_cell;
	i16           aabb_min[3];
	i16           aabb_max[3];
	f32           uv_min[2];
	f32           uv_max[2];
	bool          has_aabb;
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
	if (r < -32767)
		r = -32767;
	if (r > 32767)
		r = 32767;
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

static bake_mesh_geo_t *bake_get_mesh_geo(mesh_object_t *po, bool need_cage, bool need_needles, f32 world_cell);

static void bake_compute_scene_lp_area_and_diag(f32 *out_area, f32 *out_diag) {
	if (bake_groups == NULL || bake_groups->length == 0) {
		*out_area = 1.0f;
		*out_diag = 2.0f;
		return;
	}
	f32  wmin_x = 1e9f, wmin_y = 1e9f, wmin_z = 1e9f;
	f32  wmax_x = -1e9f, wmax_y = -1e9f, wmax_z = -1e9f;
	f32  area_sum = 0.0f;
	bool any      = false;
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
			bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, false, false, 1.0f);
			if (geo == NULL || !geo->has_aabb) {
				continue;
			}
			lp->base->transform->scale_world = lp->data->scale_pos;
			transform_build_matrix(lp->base->transform);
			const f32 *m  = lp->base->transform->world_unpack.m;
			f32        sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
			f32        sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
			f32        sz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
			f32        ws = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
			area_sum += geo->local_area * ws * ws;
			f32 xs[2] = {geo->aabb_min[0] / 32767.0f, geo->aabb_max[0] / 32767.0f};
			f32 ys[2] = {geo->aabb_min[1] / 32767.0f, geo->aabb_max[1] / 32767.0f};
			f32 zs[2] = {geo->aabb_min[2] / 32767.0f, geo->aabb_max[2] / 32767.0f};
			for (i32 c = 0; c < 8; ++c) {
				f32 x = xs[c & 1], y = ys[(c >> 1) & 1], z = zs[(c >> 2) & 1];
				f32 wx = m[0] * x + m[4] * y + m[8] * z + m[12];
				f32 wy = m[1] * x + m[5] * y + m[9] * z + m[13];
				f32 wz = m[2] * x + m[6] * y + m[10] * z + m[14];
				if (wx < wmin_x)
					wmin_x = wx;
				if (wy < wmin_y)
					wmin_y = wy;
				if (wz < wmin_z)
					wmin_z = wz;
				if (wx > wmax_x)
					wmax_x = wx;
				if (wy > wmax_y)
					wmax_y = wy;
				if (wz > wmax_z)
					wmax_z = wz;
			}
			any = true;
		}
	}
	if (!any) {
		*out_area = 1.0f;
		*out_diag = 2.0f;
		return;
	}
	f32 dx = wmax_x - wmin_x, dy = wmax_y - wmin_y, dz = wmax_z - wmin_z;
	*out_diag = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz), 0.05f);
	*out_area = fmaxf(area_sum, 1e-5f);
}

static void bake_tri_corner_angles(f32 e10x, f32 e10y, f32 e10z, f32 e20x, f32 e20y, f32 e20z, f32 e21x, f32 e21y, f32 e21z, f32 out_ang[3]) {
	f32 l10    = sqrtf(e10x * e10x + e10y * e10y + e10z * e10z);
	f32 l20    = sqrtf(e20x * e20x + e20y * e20y + e20z * e20z);
	f32 l21    = sqrtf(e21x * e21x + e21y * e21y + e21z * e21z);
	out_ang[0] = 1.0f;
	out_ang[1] = 1.0f;
	out_ang[2] = 1.0f;
	if (l10 > 1e-8f && l20 > 1e-8f) {
		f32 d      = (e10x * e20x + e10y * e20y + e10z * e20z) / (l10 * l20);
		out_ang[0] = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
	}
	if (l10 > 1e-8f && l21 > 1e-8f) {
		f32 d      = (-e10x * e21x - e10y * e21y - e10z * e21z) / (l10 * l21);
		out_ang[1] = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
	}
	if (l20 > 1e-8f && l21 > 1e-8f) {
		f32 d      = (e20x * e21x + e20y * e21y + e20z * e21z) / (l20 * l21);
		out_ang[2] = acosf(d < -1.0f ? -1.0f : (d > 1.0f ? 1.0f : d));
	}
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

	if (!e->has_aabb) {
		i16 lx0 = 32767, ly0 = 32767, lz0 = 32767;
		i16 lx1 = -32767, ly1 = -32767, lz1 = -32767;
		for (i32 v = 0; v < num_verts; ++v) {
			i16 x = pos_buf[v * 4 + 0], y = pos_buf[v * 4 + 1], z = pos_buf[v * 4 + 2];
			if (x < lx0)
				lx0 = x;
			if (y < ly0)
				ly0 = y;
			if (z < lz0)
				lz0 = z;
			if (x > lx1)
				lx1 = x;
			if (y > ly1)
				ly1 = y;
			if (z > lz1)
				lz1 = z;
		}
		e->aabb_min[0] = lx0;
		e->aabb_min[1] = ly0;
		e->aabb_min[2] = lz0;
		e->aabb_max[0] = lx1;
		e->aabb_max[1] = ly1;
		e->aabb_max[2] = lz1;
		if (tex_buf != NULL) {
			f32 u0 = 1.0f, v0 = 1.0f, u1 = 0.0f, v1 = 0.0f;
			for (i32 v = 0; v < num_verts; ++v) {
				f32 u = tex_buf[v * 2 + 0] / 32767.0f;
				f32 w = tex_buf[v * 2 + 1] / 32767.0f;
				if (u < u0)
					u0 = u;
				if (w < v0)
					v0 = w;
				if (u > u1)
					u1 = u;
				if (w > v1)
					v1 = w;
			}
			e->uv_min[0] = u0;
			e->uv_min[1] = v0;
			e->uv_max[0] = u1;
			e->uv_max[1] = v1;
		}
		else {
			e->uv_min[0] = 0.0f;
			e->uv_min[1] = 0.0f;
			e->uv_max[0] = 1.0f;
			e->uv_max[1] = 1.0f;
		}
		e->has_aabb = true;
	}

	// Build welded angle-weighted normal hash table keyed by exact quantized i16 (px, py, pz)
	u32 tbl_size = 16;
	while (tbl_size < (u32)num_verts * 2) {
		tbl_size <<= 1;
	}
	u32                   mask = tbl_size - 1;
	bake_pos_hash_slot_t *tbl  = calloc(tbl_size, sizeof(bake_pos_hash_slot_t));

	f32 *tri_fn     = malloc((size_t)tri_count * 3 * sizeof(f32));
	f32  local_area = 0.0f;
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
			local_area += 0.5f * fl;
			fnx /= fl;
			fny /= fl;
			fnz /= fl;
			tri_fn[t * 3 + 0] = fnx;
			tri_fn[t * 3 + 1] = fny;
			tri_fn[t * 3 + 2] = fnz;

			f32 ang[3];
			bake_tri_corner_angles(e10x, e10y, e10z, e20x, e20y, e20z, e21x, e21y, e21z, ang);

			u32 ids[3] = {i0, i1, i2};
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

	e->local_area = local_area;

	gpu_vertex_structure_t vs        = bake_fixed_gbuffer_vs();
	f32                   *avg_v_nor = (build_needles || build_cage) ? malloc((size_t)num_verts * 3 * sizeof(f32)) : NULL;

	if (e->averaged_vb == NULL) {
		e->averaged_vb = gpu_create_vertex_buffer((uint32_t)num_verts, &vs);
		i16 *dst       = (i16 *)gpu_vertex_buffer_lock(e->averaged_vb);
		for (i32 v = 0; v < num_verts; ++v) {
			i16                   px = pos_buf[v * 4 + 0];
			i16                   py = pos_buf[v * 4 + 1];
			i16                   pz = pos_buf[v * 4 + 2];
			bake_pos_hash_slot_t *sl = bake_hash_find_or_insert(tbl, mask, bake_pos_key(px, py, pz));
			f32                   nx = sl->nx, ny = sl->ny, nz = sl->nz;
			f32                   nl = sqrtf(nx * nx + ny * ny + nz * nz);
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
			f32                   nx = sl->nx, ny = sl->ny, nz = sl->nz;
			f32                   nl = sqrtf(nx * nx + ny * ny + nz * nz);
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
		e->flat_vb = gpu_create_vertex_buffer((uint32_t)(tri_count * 3), &vs);
		i16 *fdst  = (i16 *)gpu_vertex_buffer_lock(e->flat_vb);
		for (i32 t = 0; t < tri_count; ++t) {
			i16 fnx = bake_f32_to_s16(tri_fn[t * 3 + 0]);
			i16 fny = bake_f32_to_s16(tri_fn[t * 3 + 1]);
			i16 fnz = bake_f32_to_s16(tri_fn[t * 3 + 2]);
			for (i32 k = 0; k < 3; ++k) {
				u32 vi = ind_buf[t * 3 + k];
				i32 dv = (t * 3 + k) * 8;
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
		po->base->transform->scale_world = po->data->scale_pos;
		transform_build_matrix(po->base->transform);
		const f32 *wm     = po->base->transform->world_unpack.m;
		f32        wmin_x = 1e9f, wmin_y = 1e9f, wmin_z = 1e9f;
		for (i32 v = 0; v < num_verts; ++v) {
			f32 lx = pos_buf[v * 4 + 0] / 32767.0f;
			f32 ly = pos_buf[v * 4 + 1] / 32767.0f;
			f32 lz = pos_buf[v * 4 + 2] / 32767.0f;
			f32 wx = wm[0] * lx + wm[4] * ly + wm[8] * lz + wm[12];
			f32 wy = wm[1] * lx + wm[5] * ly + wm[9] * lz + wm[13];
			f32 wz = wm[2] * lx + wm[6] * ly + wm[10] * lz + wm[14];
			if (wx < wmin_x)
				wmin_x = wx;
			if (wy < wmin_y)
				wmin_y = wy;
			if (wz < wmin_z)
				wmin_z = wz;
		}
		f32 sx              = sqrtf(wm[0] * wm[0] + wm[1] * wm[1] + wm[2] * wm[2]);
		f32 sy              = sqrtf(wm[4] * wm[4] + wm[5] * wm[5] + wm[6] * wm[6]);
		f32 sz              = sqrtf(wm[8] * wm[8] + wm[9] * wm[9] + wm[10] * wm[10]);
		f32 ws              = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
		f32 mesh_world_area = local_area * ws * ws;
		e->world_cell       = world_cell;

		i32 est         = (i32)ceilf(mesh_world_area / fmaxf(world_cell * world_cell, 1e-8f)) + 4096;
		i32 max_needles = est < 16384 ? 16384 : (est > 131072 ? 131072 : est);
		u32 ctbl_size   = 65536;
		while (ctbl_size < (u32)max_needles * 4) {
			ctbl_size <<= 1;
		}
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

			f32 wp0x = wm[0] * p0x + wm[4] * p0y + wm[8] * p0z + wm[12];
			f32 wp0y = wm[1] * p0x + wm[5] * p0y + wm[9] * p0z + wm[13];
			f32 wp0z = wm[2] * p0x + wm[6] * p0y + wm[10] * p0z + wm[14];
			f32 wp1x = wm[0] * p1x + wm[4] * p1y + wm[8] * p1z + wm[12];
			f32 wp1y = wm[1] * p1x + wm[5] * p1y + wm[9] * p1z + wm[13];
			f32 wp1z = wm[2] * p1x + wm[6] * p1y + wm[10] * p1z + wm[14];
			f32 wp2x = wm[0] * p2x + wm[4] * p2y + wm[8] * p2z + wm[12];
			f32 wp2y = wm[1] * p2x + wm[5] * p2y + wm[9] * p2z + wm[13];
			f32 wp2z = wm[2] * p2x + wm[6] * p2y + wm[10] * p2z + wm[14];

			f32 e1x = wp1x - wp0x, e1y = wp1y - wp0y, e1z = wp1z - wp0z;
			f32 e2x = wp2x - wp0x, e2y = wp2y - wp0y, e2z = wp2z - wp0z;
			f32 u1 = sqrtf(e1x * e1x + e1y * e1y + e1z * e1z);
			if (u1 < 1e-7f) {
				continue;
			}
			f32 tx = e1x / u1, ty = e1y / u1, tz = e1z / u1;
			f32 nx    = e1y * e2z - e1z * e2y;
			f32 ny    = e1z * e2x - e1x * e2z;
			f32 nz    = e1x * e2y - e1y * e2x;
			f32 area2 = sqrtf(nx * nx + ny * ny + nz * nz);
			if (area2 < 1e-10f) {
				continue;
			}
			f32  u2        = e2x * tx + e2y * ty + e2z * tz;
			f32  v2        = area2 / u1;
			f32  u_min     = u2 < 0.0f ? u2 : 0.0f;
			f32  u_max     = u2 > u1 ? u2 : u1;
			bool single_pt = (v2 < world_cell && (u_max - u_min) < world_cell);
			i32  nv_steps  = single_pt ? 1 : (i32)ceilf(v2 / world_cell);
			if (nv_steps < 1)
				nv_steps = 1;
			if (nv_steps > 2048)
				nv_steps = 2048;

			f32 fnx = tri_fn[t * 3 + 0], fny = tri_fn[t * 3 + 1], fnz = tri_fn[t * 3 + 2];
			f32 u0   = tex_buf != NULL ? tex_buf[i0 * 2 + 0] / 32767.0f : 0.0f;
			f32 v0   = tex_buf != NULL ? tex_buf[i0 * 2 + 1] / 32767.0f : 0.0f;
			f32 uv1x = tex_buf != NULL ? tex_buf[i1 * 2 + 0] / 32767.0f : 0.0f;
			f32 uv1y = tex_buf != NULL ? tex_buf[i1 * 2 + 1] / 32767.0f : 0.0f;
			f32 uv2x = tex_buf != NULL ? tex_buf[i2 * 2 + 0] / 32767.0f : 0.0f;
			f32 uv2y = tex_buf != NULL ? tex_buf[i2 * 2 + 1] / 32767.0f : 0.0f;

			for (i32 iv = 0; iv < nv_steps && out_i < max_needles; ++iv) {
				f32 w2       = single_pt ? 0.3333334f : (((f32)iv + 0.5f) / (f32)nv_steps);
				f32 rem      = 1.0f - w2;
				i32 nu_steps = single_pt ? 1 : (i32)ceilf((rem * u1) / world_cell);
				if (nu_steps < 1)
					nu_steps = 1;
				if (nu_steps > 2048)
					nu_steps = 2048;

				for (i32 iu = 0; iu < nu_steps && out_i < max_needles; ++iu) {
					f32 w1 = single_pt ? 0.3333333f : ((((f32)iu + 0.5f) / (f32)nu_steps) * rem);
					f32 w0 = 1.0f - w1 - w2;
					f32 wx = wp0x * w0 + wp1x * w1 + wp2x * w2;
					f32 wy = wp0y * w0 + wp1y * w1 + wp2y * w2;
					f32 wz = wp0z * w0 + wp1z * w1 + wp2z * w2;

					i32 gx  = (i32)floorf((wx - wmin_x) / world_cell);
					i32 gy  = (i32)floorf((wy - wmin_y) / world_cell);
					i32 gz  = (i32)floorf((wz - wmin_z) / world_cell);
					u64 ck  = ((u64)(u32)(gx & 0xFFFFF) << 40) | ((u64)(u32)(gy & 0xFFFFF) << 20) | (u64)(u32)(gz & 0xFFFFF);
					u32 idx = bake_hash_u64(ck) & cmask;
					while (ctbl[idx].used && ctbl[idx].key != ck) {
						idx = (idx + 1) & cmask;
					}
					if (ctbl[idx].used) {
						continue;
					}
					ctbl[idx].key  = ck;
					ctbl[idx].used = 1;

					f32 cx  = p0x * w0 + p1x * w1 + p2x * w2;
					f32 cy  = p0y * w0 + p1y * w1 + p2y * w2;
					f32 cz  = p0z * w0 + p1z * w1 + p2z * w2;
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
					f32 u = u0 * w0 + uv1x * w1 + uv2x * w2;
					f32 v = v0 * w0 + uv1y * w1 + uv2y * w2;

					i32 so               = out_i * 11;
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
					i32 vo      = (s * 4 + k) * 14;
					nv[vo + 0]  = tmp_samples[so + 0];
					nv[vo + 1]  = tmp_samples[so + 1];
					nv[vo + 2]  = tmp_samples[so + 2];
					nv[vo + 3]  = sides[k];
					nv[vo + 4]  = tmp_samples[so + 3];
					nv[vo + 5]  = tmp_samples[so + 4];
					nv[vo + 6]  = tmp_samples[so + 5];
					nv[vo + 7]  = tips[k];
					nv[vo + 8]  = tmp_samples[so + 6];
					nv[vo + 9]  = tmp_samples[so + 7];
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
	mesh_data_t     *md         = po->data;
	vertex_array_t  *pos_va     = mesh_data_get_vertex_array(md, "pos");
	i32              vert_count = pos_va != NULL ? pos_va->values->length / 4 : 0;
	i32              idx_count  = md->index_array->length;
	bake_mesh_geo_t *entry      = NULL;
	for (i32 i = 0; i < bake_geo_cache_len; ++i) {
		if (bake_geo_cache[i].md == md) {
			entry = &bake_geo_cache[i];
			break;
		}
	}
	if (entry == NULL) {
		if (bake_geo_cache_len >= bake_geo_cache_cap) {
			i32 new_cap        = bake_geo_cache_cap == 0 ? 16 : bake_geo_cache_cap * 2;
			bake_geo_cache     = realloc(bake_geo_cache, (size_t)new_cap * sizeof(bake_mesh_geo_t));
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
		entry->has_aabb   = false;
	}

	if (need_needles && entry->skew_needles_vb != NULL && fabsf(entry->world_cell - world_cell) > world_cell * 0.05f) {
		gpu_buffer_destroy(entry->skew_needles_vb);
		entry->skew_needles_vb = NULL;
		if (entry->skew_needles_ib != NULL) {
			gpu_buffer_destroy(entry->skew_needles_ib);
			entry->skew_needles_ib = NULL;
		}
	}

	if (entry->averaged_vb == NULL || entry->flat_vb == NULL || (need_cage && entry->cage_vb == NULL) || (need_needles && entry->skew_needles_vb == NULL)) {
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

static gpu_pipeline_t *bake_tan_get_pipe(mesh_data_t *data, gpu_texture_format_t fmt) {
	static gpu_pipeline_t  *pipes[16] = {0};
	static i32              count     = 0;
	gpu_vertex_structure_t *st        = &data->_->structure;
	for (i32 i = 0; i < count; ++i) {
		if (pipes[i]->color_attachment[0] != fmt) {
			continue;
		}
		gpu_vertex_structure_t *vs    = pipes[i]->input_layout;
		bool                    match = vs->size == st->size;
		for (i32 j = 0; match && j < vs->size; ++j) {
			match = vs->elements[j].data == st->elements[j].data;
		}
		if (match) {
			return pipes[i];
		}
	}
	if (count >= 16) {
		return NULL;
	}
	gpu_pipeline_t *pipe         = gpu_create_pipeline();
	pipe->vertex_shader          = sys_get_shader("bake_world_to_tan.vert");
	pipe->fragment_shader        = sys_get_shader("bake_world_to_tan.frag");
	gpu_vertex_structure_t *vs   = calloc(1, sizeof(gpu_vertex_structure_t));
	*vs                          = *st;
	pipe->input_layout           = vs;
	pipe->color_attachment_count = 1;
	pipe->color_attachment[0]    = fmt;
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

static gpu_texture_t *bake_crease_tex         = NULL;
static i32            bake_crease_cached_gi   = -1;
static u64            bake_crease_cached_hash = 0;
static f32            bake_crease_cached_band = -1.0f;

static void bake_release_temp_targets(void) {
	gpu_execute_and_wait();
	bake_release_rt("baketex0");
	bake_release_rt("baketex1");
	bake_release_rt("baketex2");
	bake_release_rt("baketex_flat");
	bake_release_rt("baketex_tile32");
	bake_release_rt("baketex_denoise");
	if (bake_crease_tex != NULL) {
		gpu_delete_texture(bake_crease_tex);
		bake_crease_tex = NULL;
	}
	bake_crease_cached_gi   = -1;
	bake_crease_cached_hash = 0;
	bake_crease_cached_band = -1.0f;
	gpu_execute_and_wait();
	gpu_cleanup();
}

static void bake_ensure_targets(i32 w, i32 h, bool need_flat, bool need_denoise) {
	bake_ensure_rt("baketex0", w, h, "RGBA128", GPU_TEXTURE_FORMAT_RGBA128);
	bake_ensure_rt("baketex1", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	bake_ensure_rt("baketex2", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	bake_ensure_rt("baketex_tile32", w, h, "RGBA32", GPU_TEXTURE_FORMAT_RGBA32);
	if (need_flat) {
		bake_ensure_rt("baketex_flat", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	}
	else {
		bake_release_rt("baketex_flat");
	}
	if (need_denoise) {
		bake_ensure_rt("baketex_denoise", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	}
	else {
		bake_release_rt("baketex_denoise");
	}
	if (render_path_raytrace_f32a == NULL) {
		render_path_raytrace_f32a = f32_array_create(36);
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
                          f32 curv_str, f32 id_seed, f32 use_skew, f32 use_offset, f32 use_flat, f32 quick_mode, const bake_tile_t *tile) {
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
	f[11]  = quick_mode;
	f[12]  = tile != NULL ? (f32)tile->px0 : 0.0f;
	f[13]  = tile != NULL ? (f32)tile->py0 : 0.0f;
	f[14]  = tile != NULL ? (f32)tile->full_w : (f32)dst->width;
	f[15]  = tile != NULL ? (f32)tile->full_h : (f32)dst->height;
	_gpu_raytrace_dispatch_rays(dst, render_path_raytrace_f32a);
}

static void bake_run_proj_accum(gpu_texture_t *t0, gpu_texture_t *t1, gpu_texture_t *tflat, gpu_texture_t *skew_tex, gpu_texture_t *offset_tex,
                                gpu_texture_t *saved_envmap, gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank, gpu_texture_t *dst, f32 mode,
                                f32 off, f32 dist, f32 ao_str, f32 up_axis, const bake_tile_t *tile) {
	i32            fw       = tile != NULL ? tile->full_w : dst->width;
	i32            fh       = tile != NULL ? tile->full_h : dst->height;
	i32            frames   = (fw >= 8192 || fh >= 8192) ? 2 : ((fw >= 4096 || fh >= 4096) ? 4 : 6);
	gpu_texture_t *env_bind = skew_tex != NULL ? skew_tex : saved_envmap;
	f32            use_sk   = skew_tex != NULL ? 1.0f : 0.0f;
	f32            use_of   = offset_tex != NULL ? 1.0f : 0.0f;
	for (i32 frame = 0; frame < frames; ++frame) {
		bake_run_proj(t0, t1, tflat, env_bind, sobol, scramble, rank, offset_tex, dst, mode, off, dist, (f32)frame, ao_str, up_axis, 1.25f, 0.0f, use_sk,
		              use_of, 1.0f, 0.0f, tile);
		gpu_execute_and_wait();
	}
}

static gpu_texture_t *bake_denoise_tile(gpu_texture_t *b0, gpu_texture_t *b1, gpu_texture_t *b2, gpu_texture_t *bden, gpu_texture_t *env, gpu_texture_t *sobol,
                                        gpu_texture_t *scramble, gpu_texture_t *rank, bool is_normal_map, const bake_tile_t *tile) {
	i32            fw     = tile != NULL ? tile->full_w : b2->width;
	i32            fh     = tile != NULL ? tile->full_h : b2->height;
	i32            passes = (fw >= 4096 || fh >= 4096) ? 2 : 1;
	gpu_texture_t *src    = b2;
	gpu_texture_t *dst    = bden;
	for (i32 p = 0; p < passes; ++p) {
		bake_run_proj(b0, b1, src, env, sobol, scramble, rank, env, dst, 9.0f, 0.0f, 1.0f, 0.0f, 1.0f, is_normal_map ? 1.0f : 0.0f, 1.0f, 0.0f, 0.0f, 0.0f,
		              0.0f, 0.0f, tile);
		gpu_execute_and_wait();
		gpu_texture_t *tmp = src;
		src                = dst;
		dst                = tmp;
	}
	return src;
}

typedef struct bake_world_edge_slot {
	u64 ka;
	u64 kb;
	f32 ax;
	f32 ay;
	f32 az;
	f32 bx;
	f32 by;
	f32 bz;
	f32 fn1x;
	f32 fn1y;
	f32 fn1z;
	f32 fn2x;
	f32 fn2y;
	f32 fn2z;
	u8  count;
} bake_world_edge_slot_t;

static u64 bake_compute_lp_hash(bake_group_t *g) {
	u64 h = 14695981039346656037ULL;
	for (i32 i = 0; i < g->lp_uids->length; ++i) {
		mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(lp)) {
			continue;
		}
		h ^= (u64)(u32)lp->base->uid;
		h *= 1099511628211ULL;
		h ^= (u64)(uintptr_t)lp->data->_->vertex_buffer;
		h *= 1099511628211ULL;
		h ^= (u64)(uintptr_t)lp->data->_->index_buffer;
		h *= 1099511628211ULL;
		h ^= (u64)lp->data->_->index_buffer->count;
		h *= 1099511628211ULL;
		const u32 sp = *(const u32 *)&lp->data->scale_pos;
		h ^= (u64)sp;
		h *= 1099511628211ULL;
		const u32 *m = (const u32 *)lp->base->transform->world_unpack.m;
		for (i32 j = 0; j < 16; ++j) {
			h ^= (u64)m[j];
			h *= 1099511628211ULL;
		}
	}
	return h;
}

static gpu_texture_t *bake_ensure_group_crease_tex(bake_group_t *g, i32 gi, f32 ray_off) {
	f32 band    = 2.0f * fmaxf(ray_off, 0.001f);
	u64 lp_hash = bake_compute_lp_hash(g);
	if (bake_crease_tex != NULL && bake_crease_cached_gi == gi && bake_crease_cached_hash == lp_hash && fabsf(bake_crease_cached_band - band) <= 1e-5f) {
		return bake_crease_tex;
	}

	f32 wmin_x = 1e9f, wmin_y = 1e9f, wmin_z = 1e9f;
	f32 wmax_x = -1e9f, wmax_y = -1e9f, wmax_z = -1e9f;
	i32 total_tris = 0;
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
		const f32 *m  = lp->base->transform->world_unpack.m;
		const i16 *pb = pva->values->buffer;
		i32        nv = pva->values->length / 4;
		for (i32 v = 0; v < nv; ++v) {
			f32 lx = pb[v * 4 + 0] / 32767.0f;
			f32 ly = pb[v * 4 + 1] / 32767.0f;
			f32 lz = pb[v * 4 + 2] / 32767.0f;
			f32 wx = m[0] * lx + m[4] * ly + m[8] * lz + m[12];
			f32 wy = m[1] * lx + m[5] * ly + m[9] * lz + m[13];
			f32 wz = m[2] * lx + m[6] * ly + m[10] * lz + m[14];
			if (wx < wmin_x)
				wmin_x = wx;
			if (wy < wmin_y)
				wmin_y = wy;
			if (wz < wmin_z)
				wmin_z = wz;
			if (wx > wmax_x)
				wmax_x = wx;
			if (wy > wmax_y)
				wmax_y = wy;
			if (wz > wmax_z)
				wmax_z = wz;
		}
		total_tris += lp->data->index_array->length / 3;
	}
	if (total_tris <= 0) {
		return NULL;
	}

	f32 span_x = fmaxf(wmax_x - wmin_x, 1e-4f);
	f32 span_y = fmaxf(wmax_y - wmin_y, 1e-4f);
	f32 span_z = fmaxf(wmax_z - wmin_z, 1e-4f);

	u32 tbl_size = 64;
	u32 min_size = (u32)total_tris * 6;
	while (tbl_size < min_size) {
		tbl_size <<= 1;
	}
	u32                     mask = tbl_size - 1;
	bake_pos_hash_slot_t   *vtbl = calloc(tbl_size, sizeof(bake_pos_hash_slot_t));
	bake_world_edge_slot_t *etbl = calloc(tbl_size, sizeof(bake_world_edge_slot_t));

	for (i32 li = 0; li < g->lp_uids->length; ++li) {
		mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
		if (!bake_groups_is_valid_mesh(lp)) {
			continue;
		}
		vertex_array_t *pva = mesh_data_get_vertex_array(lp->data, "pos");
		if (pva == NULL || lp->data->index_array == NULL || lp->data->index_array->length < 3) {
			continue;
		}
		const f32 *m       = lp->base->transform->world_unpack.m;
		const i16 *pos_buf = pva->values->buffer;
		i32        num_v   = pva->values->length / 4;
		const u32 *ind_buf = lp->data->index_array->buffer;
		i32        tri_cnt = lp->data->index_array->length / 3;
		for (i32 t = 0; t < tri_cnt; ++t) {
			u32 ids[3] = {ind_buf[t * 3 + 0], ind_buf[t * 3 + 1], ind_buf[t * 3 + 2]};
			if ((i32)ids[0] >= num_v || (i32)ids[1] >= num_v || (i32)ids[2] >= num_v) {
				continue;
			}
			f32 wp[3][3];
			u64 wk[3];
			for (i32 k = 0; k < 3; ++k) {
				u32 vi   = ids[k];
				f32 lx   = pos_buf[vi * 4 + 0] / 32767.0f;
				f32 ly   = pos_buf[vi * 4 + 1] / 32767.0f;
				f32 lz   = pos_buf[vi * 4 + 2] / 32767.0f;
				f32 wx   = m[0] * lx + m[4] * ly + m[8] * lz + m[12];
				f32 wy   = m[1] * lx + m[5] * ly + m[9] * lz + m[13];
				f32 wz   = m[2] * lx + m[6] * ly + m[10] * lz + m[14];
				wp[k][0] = wx;
				wp[k][1] = wy;
				wp[k][2] = wz;
				i32 qx   = (i32)roundf(((wx - wmin_x) / span_x) * 1048575.0f);
				i32 qy   = (i32)roundf(((wy - wmin_y) / span_y) * 1048575.0f);
				i32 qz   = (i32)roundf(((wz - wmin_z) / span_z) * 1048575.0f);
				if (qx < 0)
					qx = 0;
				else if (qx > 1048575)
					qx = 1048575;
				if (qy < 0)
					qy = 0;
				else if (qy > 1048575)
					qy = 1048575;
				if (qz < 0)
					qz = 0;
				else if (qz > 1048575)
					qz = 1048575;
				wk[k] = ((u64)(u32)qx << 40) | ((u64)(u32)qy << 20) | (u64)(u32)qz;
			}
			f32 e10x = wp[1][0] - wp[0][0], e10y = wp[1][1] - wp[0][1], e10z = wp[1][2] - wp[0][2];
			f32 e20x = wp[2][0] - wp[0][0], e20y = wp[2][1] - wp[0][1], e20z = wp[2][2] - wp[0][2];
			f32 e21x = wp[2][0] - wp[1][0], e21y = wp[2][1] - wp[1][1], e21z = wp[2][2] - wp[1][2];
			f32 fnx = e10y * e20z - e10z * e20y;
			f32 fny = e10z * e20x - e10x * e20z;
			f32 fnz = e10x * e20y - e10y * e20x;
			f32 fl  = sqrtf(fnx * fnx + fny * fny + fnz * fnz);
			if (fl <= 1e-10f) {
				continue;
			}
			fnx /= fl;
			fny /= fl;
			fnz /= fl;

			f32 ang[3];
			bake_tri_corner_angles(e10x, e10y, e10z, e20x, e20y, e20z, e21x, e21y, e21z, ang);
			for (i32 k = 0; k < 3; ++k) {
				bake_pos_hash_slot_t *vs = bake_hash_find_or_insert(vtbl, mask, wk[k]);
				vs->nx += fnx * ang[k];
				vs->ny += fny * ang[k];
				vs->nz += fnz * ang[k];
			}
			for (i32 e = 0; e < 3; ++e) {
				i32 a  = e;
				i32 b  = (e + 1) % 3;
				u64 ka = wk[a], kb = wk[b];
				if (ka == kb) {
					continue;
				}
				if (ka > kb) {
					u64 kt = ka;
					ka     = kb;
					kb     = kt;
					i32 it = a;
					a      = b;
					b      = it;
				}
				u32 idx = bake_hash_u64(ka ^ (kb * 0x9E3779B97F4A7C15ULL)) & mask;
				while (etbl[idx].count != 0 && (etbl[idx].ka != ka || etbl[idx].kb != kb)) {
					idx = (idx + 1) & mask;
				}
				if (etbl[idx].count == 0) {
					etbl[idx].ka    = ka;
					etbl[idx].kb    = kb;
					etbl[idx].ax    = wp[a][0];
					etbl[idx].ay    = wp[a][1];
					etbl[idx].az    = wp[a][2];
					etbl[idx].bx    = wp[b][0];
					etbl[idx].by    = wp[b][1];
					etbl[idx].bz    = wp[b][2];
					etbl[idx].fn1x  = fnx;
					etbl[idx].fn1y  = fny;
					etbl[idx].fn1z  = fnz;
					etbl[idx].count = 1;
				}
				else if (etbl[idx].count == 1) {
					etbl[idx].fn2x  = fnx;
					etbl[idx].fn2y  = fny;
					etbl[idx].fn2z  = fnz;
					etbl[idx].count = 2;
				}
				else {
					etbl[idx].fn2x += fnx;
					etbl[idx].fn2y += fny;
					etbl[idx].fn2z += fnz;
					etbl[idx].count = 3;
				}
			}
		}
	}

	f32 *tex       = calloc(512 * 512 * 4, sizeof(f32));
	i32  seg_count = 0;
	for (u32 i = 0; i < tbl_size && seg_count < 32768; ++i) {
		if (etbl[i].count < 2) {
			continue;
		}
		f32 f2x = etbl[i].fn2x, f2y = etbl[i].fn2y, f2z = etbl[i].fn2z;
		f32 f2l = sqrtf(f2x * f2x + f2y * f2y + f2z * f2z);
		if (f2l <= 1e-6f) {
			continue;
		}
		f2x /= f2l;
		f2y /= f2l;
		f2z /= f2l;
		f32 fdot = etbl[i].fn1x * f2x + etbl[i].fn1y * f2y + etbl[i].fn1z * f2z;
		if (fdot >= 0.9995f) {
			continue;
		}
		f32 dx     = etbl[i].bx - etbl[i].ax;
		f32 dy     = etbl[i].by - etbl[i].ay;
		f32 dz     = etbl[i].bz - etbl[i].az;
		f32 len_ab = sqrtf(dx * dx + dy * dy + dz * dz);
		if (len_ab < 1e-6f) {
			continue;
		}
		bake_pos_hash_slot_t *va  = bake_hash_find_or_insert(vtbl, mask, etbl[i].ka);
		f32                   nax = va->nx, nay = va->ny, naz = va->nz;
		f32                   nal = sqrtf(nax * nax + nay * nay + naz * naz);
		if (nal > 1e-6f) {
			nax /= nal;
			nay /= nal;
			naz /= nal;
		}
		else {
			nax = etbl[i].fn1x;
			nay = etbl[i].fn1y;
			naz = etbl[i].fn1z;
		}

		bake_pos_hash_slot_t *vb  = bake_hash_find_or_insert(vtbl, mask, etbl[i].kb);
		f32                   nbx = vb->nx, nby = vb->ny, nbz = vb->nz;
		f32                   nbl = sqrtf(nbx * nbx + nby * nby + nbz * nbz);
		if (nbl > 1e-6f) {
			nbx /= nbl;
			nby /= nbl;
			nbz /= nbl;
		}
		else {
			nbx = etbl[i].fn1x;
			nby = etbl[i].fn1y;
			nbz = etbl[i].fn1z;
		}

		f32 nex = etbl[i].fn1x + f2x, ney = etbl[i].fn1y + f2y, nez = etbl[i].fn1z + f2z;
		f32 nel = sqrtf(nex * nex + ney * ney + nez * nez);
		if (nel > 1e-5f) {
			nex /= nel;
			ney /= nel;
			nez /= nel;
		}
		else {
			nex = nax;
			ney = nay;
			nez = naz;
		}

		i32 base       = (131072 + seg_count * 4) * 4;
		tex[base + 0]  = etbl[i].ax;
		tex[base + 1]  = etbl[i].ay;
		tex[base + 2]  = etbl[i].az;
		tex[base + 3]  = nez;
		tex[base + 4]  = etbl[i].bx;
		tex[base + 5]  = etbl[i].by;
		tex[base + 6]  = etbl[i].bz;
		tex[base + 7]  = len_ab;
		tex[base + 8]  = nax;
		tex[base + 9]  = nay;
		tex[base + 10] = naz;
		tex[base + 11] = nex;
		tex[base + 12] = nbx;
		tex[base + 13] = nby;
		tex[base + 14] = nbz;
		tex[base + 15] = ney;
		seg_count++;
	}
	free(vtbl);
	free(etbl);

	f32 pad    = band + 0.001f;
	f32 gmin_x = wmin_x - pad, gmin_y = wmin_y - pad, gmin_z = wmin_z - pad;
	f32 gmax_x = wmax_x + pad, gmax_y = wmax_y + pad, gmax_z = wmax_z + pad;
	f32 inv_stepx = 1.0f / fmaxf((gmax_x - gmin_x) / 32.0f, 1e-5f);
	f32 inv_stepy = 1.0f / fmaxf((gmax_y - gmin_y) / 32.0f, 1e-5f);
	f32 inv_stepz = 1.0f / fmaxf((gmax_z - gmin_z) / 32.0f, 1e-5f);

	tex[0] = gmin_x;
	tex[1] = gmin_y;
	tex[2] = gmin_z;
	tex[3] = band;
	tex[4] = inv_stepx;
	tex[5] = inv_stepy;
	tex[6] = inv_stepz;
	tex[7] = (f32)seg_count;

	if (seg_count > 0) {
		i32 *cell_cnt = calloc(32768, sizeof(i32));
		i32 *cell_off = calloc(32768, sizeof(i32));
		for (i32 s = 0; s < seg_count; ++s) {
			i32 b  = (131072 + s * 4) * 4;
			f32 ax = tex[b + 0], ay = tex[b + 1], az = tex[b + 2];
			f32 bx = tex[b + 4], by = tex[b + 5], bz = tex[b + 6];
			i32 x0 = (i32)floorf((fminf(ax, bx) - band - gmin_x) * inv_stepx);
			i32 y0 = (i32)floorf((fminf(ay, by) - band - gmin_y) * inv_stepy);
			i32 z0 = (i32)floorf((fminf(az, bz) - band - gmin_z) * inv_stepz);
			i32 x1 = (i32)floorf((fmaxf(ax, bx) + band - gmin_x) * inv_stepx);
			i32 y1 = (i32)floorf((fmaxf(ay, by) + band - gmin_y) * inv_stepy);
			i32 z1 = (i32)floorf((fmaxf(az, bz) + band - gmin_z) * inv_stepz);
			if (x0 < 0)
				x0 = 0;
			if (y0 < 0)
				y0 = 0;
			if (z0 < 0)
				z0 = 0;
			if (x1 > 31)
				x1 = 31;
			if (y1 > 31)
				y1 = 31;
			if (z1 > 31)
				z1 = 31;
			for (i32 gz = z0; gz <= z1; ++gz) {
				for (i32 gy = y0; gy <= y1; ++gy) {
					for (i32 gx = x0; gx <= x1; ++gx) {
						i32 cid = gx + gy * 32 + gz * 1024;
						if (cell_cnt[cid] < 64) {
							cell_cnt[cid]++;
						}
					}
				}
			}
		}
		i32 cur_off = 0;
		for (i32 c = 0; c < 32768; ++c) {
			i32 avail = 98302 - cur_off;
			if (avail <= 0) {
				cell_cnt[c] = 0;
			}
			else if (cell_cnt[c] > avail) {
				cell_cnt[c] = avail;
			}
			cell_off[c] = cur_off;
			i32 h       = (2 + c) * 4;
			tex[h + 0]  = (f32)cur_off;
			tex[h + 1]  = (f32)cell_cnt[c];
			cur_off += cell_cnt[c];
			cell_cnt[c] = 0;
		}
		for (i32 s = 0; s < seg_count; ++s) {
			i32 b  = (131072 + s * 4) * 4;
			f32 ax = tex[b + 0], ay = tex[b + 1], az = tex[b + 2];
			f32 bx = tex[b + 4], by = tex[b + 5], bz = tex[b + 6];
			i32 x0 = (i32)floorf((fminf(ax, bx) - band - gmin_x) * inv_stepx);
			i32 y0 = (i32)floorf((fminf(ay, by) - band - gmin_y) * inv_stepy);
			i32 z0 = (i32)floorf((fminf(az, bz) - band - gmin_z) * inv_stepz);
			i32 x1 = (i32)floorf((fmaxf(ax, bx) + band - gmin_x) * inv_stepx);
			i32 y1 = (i32)floorf((fmaxf(ay, by) + band - gmin_y) * inv_stepy);
			i32 z1 = (i32)floorf((fmaxf(az, bz) + band - gmin_z) * inv_stepz);
			if (x0 < 0)
				x0 = 0;
			if (y0 < 0)
				y0 = 0;
			if (z0 < 0)
				z0 = 0;
			if (x1 > 31)
				x1 = 31;
			if (y1 > 31)
				y1 = 31;
			if (z1 > 31)
				z1 = 31;
			for (i32 gz = z0; gz <= z1; ++gz) {
				for (i32 gy = y0; gy <= y1; ++gy) {
					for (i32 gx = x0; gx <= x1; ++gx) {
						i32 cid = gx + gy * 32 + gz * 1024;
						i32 lim = (i32)(tex[(2 + cid) * 4 + 1] + 0.5f);
						if (cell_cnt[cid] < lim) {
							i32 ridx      = (32770 + cell_off[cid] + cell_cnt[cid]) * 4;
							tex[ridx + 0] = (f32)(131072 + s * 4);
							cell_cnt[cid]++;
						}
					}
				}
			}
		}
		free(cell_cnt);
		free(cell_off);
	}

	if (bake_crease_tex != NULL) {
		gpu_delete_texture(bake_crease_tex);
	}
	bake_crease_tex = calloc(1, sizeof(gpu_texture_t));
	gpu_texture_init_from_bytes(bake_crease_tex, tex, 512, 512, GPU_TEXTURE_FORMAT_RGBA128, false);
	free(tex);
	bake_crease_cached_gi   = gi;
	bake_crease_cached_hash = lp_hash;
	bake_crease_cached_band = band;
	return bake_crease_tex;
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

static void bake_tile_blit_to_cpu(u8 *dst_rgba, gpu_texture_t *src_tex, gpu_texture_t *tile32, const bake_tile_t *t);

static void bake_exec_group(bake_group_t *g, i32 gi, u32 effective_mask, bool quick_only, i32 res_x, i32 res_y, i32 tile_w, i32 tile_h,
                            gpu_texture_t *saved_envmap, gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank, gpu_texture_t *quick_nor_rt,
                            u8 *cpu_nor, u8 *cpu_ao, u8 *cpu_curv, u8 *cpu_height, u8 *cpu_thick, u8 *cpu_bent, u8 *cpu_objid, u8 *cpu_matid) {
	render_target_t *baketex0        = any_map_get(render_path_render_targets, "baketex0");
	render_target_t *baketex1        = any_map_get(render_path_render_targets, "baketex1");
	render_target_t *baketex2        = any_map_get(render_path_render_targets, "baketex2");
	render_target_t *baketex_flat    = any_map_get(render_path_render_targets, "baketex_flat");
	render_target_t *baketex_tile32  = any_map_get(render_path_render_targets, "baketex_tile32");
	render_target_t *baketex_denoise = any_map_get(render_path_render_targets, "baketex_denoise");
	gpu_texture_t   *tile32          = baketex_tile32 != NULL ? baketex_tile32->_image : NULL;
	gpu_texture_t   *bden            = baketex_denoise != NULL ? baketex_denoise->_image : baketex1->_image;

	if (g_context->merged_object != NULL) {
		g_context->merged_object->base->visible = false;
	}
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *po = g_project->_->paint_objects->buffer[i];
		po->base->visible = false;
	}

	// 1. Pre-cache LP geometry and compute group UV bounding box for empty-tile skipping
	gpu_pipeline_t *fpipe    = bake_gbuffer_get_fixed_pipe();
	i32             valid_lp = 0;
	f32             u_min = 1.0f, v_min = 1.0f, u_max = 0.0f, v_max = 0.0f;
	for (i32 i = 0; i < g->lp_uids->length; ++i) {
		mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(lp)) {
			continue;
		}
		bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, false, false, 1.0f);
		if (geo == NULL || geo->averaged_vb == NULL || geo->flat_vb == NULL || fpipe == NULL) {
			continue;
		}
		if (geo->uv_min[0] < u_min)
			u_min = geo->uv_min[0];
		if (geo->uv_min[1] < v_min)
			v_min = geo->uv_min[1];
		if (geo->uv_max[0] > u_max)
			u_max = geo->uv_max[0];
		if (geo->uv_max[1] > v_max)
			v_max = geo->uv_max[1];
		valid_lp++;
	}
	if (valid_lp == 0) {
		return;
	}
	u_min -= 2.0f / (f32)res_x;
	v_min -= 2.0f / (f32)res_y;
	u_max += 2.0f / (f32)res_x;
	v_max += 2.0f / (f32)res_y;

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
	gpu_texture_t *env_skew   = skew_tex != NULL ? skew_tex : saved_envmap;
	f32            use_skew   = (skew_tex != NULL && baketex_flat != NULL) ? 1.0f : 0.0f;
	f32            use_offset = offset_tex != NULL ? 1.0f : 0.0f;
	f32            use_flat   = baketex_flat != NULL ? 1.0f : 0.0f;
	gpu_texture_t *crease_tex = (use_skew > 0.5f) ? bake_ensure_group_crease_tex(g, gi, ray_off) : NULL;

	string_array_t *init_add = any_array_create_from_raw((void *[]){"baketex1"}, 1);
	string_array_t *flat_add = baketex_flat != NULL ? any_array_create_from_raw((void *[]){"baketex_flat"}, 1) : NULL;

	i32 tiles_x = (res_x + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;
	i32 tiles_y = (res_y + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;

	for (i32 ty = 0; ty < tiles_y; ++ty) {
		for (i32 tx = 0; tx < tiles_x; ++tx) {
			bake_tile_t t   = bake_make_tile(tx, ty, res_x, res_y, tile_w, tile_h);
			f32         tu0 = (f32)t.px0 / (f32)res_x;
			f32         tv0 = (f32)t.py0 / (f32)res_y;
			f32         tu1 = (f32)(t.px0 + t.tile_w) / (f32)res_x;
			f32         tv1 = (f32)(t.py0 + t.tile_h) / (f32)res_y;
			if (tu1 < u_min || tu0 > u_max || tv1 < v_min || tv0 > v_max) {
				continue;
			}

			f32 uv_sx = (f32)res_x / (f32)t.tile_w;
			f32 uv_sy = (f32)res_y / (f32)t.tile_h;
			f32 uv_ox = -(f32)t.px0 / (f32)t.tile_w;
			f32 uv_oy = -(f32)t.py0 / (f32)t.tile_h;

			// 3. Rasterize this group's LP meshes for the current tile into baketex0/baketex1/baketex_flat
			render_path_set_target("baketex0", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
			render_path_end();
			render_path_set_target("baketex1", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
			render_path_end();
			if (baketex_flat != NULL) {
				render_path_set_target("baketex_flat", NULL, NULL, GPU_CLEAR_COLOR, 0x00000000, 0.0f);
				render_path_end();
			}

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

				render_path_set_target("baketex0", init_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
				gpu_set_pipeline(fpipe);
				gpu_set_mat4(0, lp->base->transform->world_unpack);
				gpu_set_mat4(64, nmat);
				gpu_set_float4(128, uv_sx, uv_sy, uv_ox, uv_oy);
				gpu_set_vertex_buffer(geo->averaged_vb);
				gpu_set_index_buffer(lp->data->_->index_buffer);
				gpu_draw();
				render_path_end();

				if (flat_add != NULL) {
					render_path_set_target("baketex0", flat_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
					gpu_set_pipeline(fpipe);
					gpu_set_mat4(0, lp->base->transform->world_unpack);
					gpu_set_mat4(64, nmat);
					gpu_set_float4(128, uv_sx, uv_sy, uv_ox, uv_oy);
					gpu_set_vertex_buffer(geo->flat_vb);
					gpu_set_index_buffer(geo->flat_ib);
					gpu_draw();
					render_path_end();
				}
			}

			gpu_texture_t *tflat = baketex_flat != NULL ? baketex_flat->_image : baketex1->_image;
			if (use_skew > 0.5f && crease_tex != NULL) {
				bake_run_proj(baketex0->_image, baketex1->_image, baketex_flat->_image, skew_tex, sobol, scramble, rank, crease_tex, baketex2->_image, 10.0f,
				              ray_off, ray_dist, (f32)gi, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &t);
				gpu_execute_and_wait();
				gpu_texture_t *swap_tex = baketex_flat->_image;
				baketex_flat->_image    = baketex2->_image;
				baketex2->_image        = swap_tex;
				tflat                   = baketex_flat->_image;
			}

			// 4A. Maps using baketex0 + baketex1 + baketex_flat + skew/offset maps
			if (!quick_only) {
				if ((effective_mask & BAKE_MAP_HEIGHT) != 0 && cpu_height != NULL) {
					bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 1.0f, ray_off,
					              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat, 0.0f, &t);
					bake_tile_blit_to_cpu(cpu_height, baketex2->_image, tile32, &t);
				}
				if ((effective_mask & BAKE_MAP_OBJECTID) != 0 && cpu_objid != NULL) {
					bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 2.0f, ray_off,
					              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat, 0.0f, &t);
					bake_tile_blit_to_cpu(cpu_objid, baketex2->_image, tile32, &t);
				}
				if ((effective_mask & BAKE_MAP_MATERIALID) != 0 && cpu_matid != NULL) {
					bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 2.0f, ray_off,
					              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 113.0f, use_skew, use_offset, use_flat, 0.0f, &t);
					bake_tile_blit_to_cpu(cpu_matid, baketex2->_image, tile32, &t);
				}
				if ((effective_mask & BAKE_MAP_AO) != 0 && cpu_ao != NULL) {
					bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
					                    6.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis, &t);
					gpu_texture_t *den =
					    bake_denoise_tile(baketex0->_image, baketex1->_image, baketex2->_image, bden, saved_envmap, sobol, scramble, rank, false, &t);
					bake_tile_blit_to_cpu(cpu_ao, den, tile32, &t);
				}
				if ((effective_mask & BAKE_MAP_BENT_NORMAL) != 0 && cpu_bent != NULL) {
					bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
					                    7.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis, &t);
					gpu_texture_t *den =
					    bake_denoise_tile(baketex0->_image, baketex1->_image, baketex2->_image, bden, saved_envmap, sobol, scramble, rank, true, &t);
					bake_tile_blit_to_cpu(cpu_bent, den, tile32, &t);
				}
				if ((effective_mask & BAKE_MAP_THICKNESS) != 0 && cpu_thick != NULL) {
					bake_run_proj_accum(baketex0->_image, baketex1->_image, tflat, skew_tex, offset_tex, saved_envmap, sobol, scramble, rank, baketex2->_image,
					                    8.0f, ray_off, ray_dist, g_context->bake_ao_strength, (f32)g_context->bake_up_axis, &t);
					gpu_texture_t *den =
					    bake_denoise_tile(baketex0->_image, baketex1->_image, baketex2->_image, bden, saved_envmap, sobol, scramble, rank, false, &t);
					bake_tile_blit_to_cpu(cpu_thick, den, tile32, &t);
				}
			}

			// 4B. Curvature + Normal last (reuses baketex2 for HP world normals and baketex1 for Curvature / padding ping-pong)
			if ((effective_mask & (BAKE_MAP_NORMAL | BAKE_MAP_CURVATURE)) != 0) {
				f32 qmode = (quick_only && (effective_mask & BAKE_MAP_CURVATURE) == 0) ? 1.0f : 0.0f;
				bake_run_proj(baketex0->_image, baketex1->_image, tflat, env_skew, sobol, scramble, rank, offset_tex, baketex2->_image, 0.0f, ray_off, ray_dist,
				              (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f, use_skew, use_offset, use_flat, qmode, &t);
				gpu_execute_and_wait();

				if (!quick_only && (effective_mask & BAKE_MAP_CURVATURE) != 0 && cpu_curv != NULL) {
					bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex1->_image,
					              3.0f, ray_off, ray_dist, (f32)gi, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &t);
					bake_tile_blit_to_cpu(cpu_curv, baketex1->_image, tile32, &t);
				}

				if ((effective_mask & BAKE_MAP_NORMAL) != 0 && (quick_only ? quick_nor_rt != NULL : cpu_nor != NULL) && tile32 != NULL) {
					// Pad baketex2 by 2 passes before tangent conversion so UV border texels do not sample (0,0,0)
					bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex1->_image,
					              5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &t);
					gpu_execute_and_wait();
					bake_run_proj(baketex0->_image, baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, saved_envmap, baketex2->_image,
					              5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &t);
					gpu_execute_and_wait();

					draw_begin(tile32, true, 0x00000000);
					draw_end();

					_gpu_begin(tile32, NULL, NULL, GPU_CLEAR_NONE, 0, 0.0f);
					for (i32 i = 0; i < g->lp_uids->length; ++i) {
						mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
						if (!bake_groups_is_valid_mesh(lp)) {
							continue;
						}
						gpu_pipeline_t *tpipe = bake_tan_get_pipe(lp->data, tile32->format);
						if (tpipe == NULL) {
							continue;
						}
						lp->base->transform->scale_world = lp->data->scale_pos;
						transform_build_matrix(lp->base->transform);
						mat4_t nmat = mat4_transpose(mat4_inv(lp->base->transform->world));

						gpu_set_pipeline(tpipe);
						gpu_set_texture(0, baketex2->_image);
						gpu_set_mat4(0, lp->base->transform->world_unpack);
						gpu_set_mat4(64, nmat);
						gpu_set_float4(128, uv_sx, uv_sy, uv_ox, uv_oy);
						gpu_set_vertex_buffer(lp->data->_->vertex_buffer);
						gpu_set_index_buffer(lp->data->_->index_buffer);
						gpu_draw();
					}
					gpu_set_texture(0, NULL);
					gpu_end();

					if (quick_only) {
						bake_composite_masked_sub(quick_nor_rt, tile32, t.lx0, t.ly0, t.core_w, t.core_h, t.core_x, t.core_y);
					}
					else {
						bake_tile_blit_to_cpu(cpu_nor, tile32, tile32, &t);
					}
				}
			}
		}
	}

	array_free(init_add);
	free(init_add);
	if (flat_add != NULL) {
		array_free(flat_add);
		free(flat_add);
	}

	g->dirty = false;
	gpu_execute_and_wait();
}

static void bake_pad_texture_tiled(gpu_texture_t *tex, gpu_texture_t *b0, gpu_texture_t *b1, gpu_texture_t *b2, gpu_texture_t *env, gpu_texture_t *sobol,
                                   gpu_texture_t *scramble, gpu_texture_t *rank, i32 passes, i32 tile_w, i32 tile_h) {
	if (tex == NULL || !bake_load_rt_shader("raytrace_bake_proj")) {
		return;
	}
	i32 full_w = tex->width;
	i32 full_h = tex->height;
	if (full_w <= tile_w && full_h <= tile_h) {
		for (i32 p = 0; p < passes; ++p) {
			bake_run_proj(b0, b1, tex, env, sobol, scramble, rank, env, b2, 5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, NULL);
			bake_copy_full(tex, b2);
		}
		gpu_execute_and_wait();
		return;
	}
	i32 tiles_x = (full_w + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;
	i32 tiles_y = (full_h + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;
	for (i32 ty = 0; ty < tiles_y; ++ty) {
		for (i32 tx = 0; tx < tiles_x; ++tx) {
			bake_tile_t t = bake_make_tile(tx, ty, full_w, full_h, tile_w, tile_h);
			bake_copy_sub(b1, tex, t.px0, t.py0, t.tile_w, t.tile_h, 0, 0, true);
			gpu_execute_and_wait();
			gpu_texture_t *src = b1;
			gpu_texture_t *dst = b2;
			for (i32 p = 0; p < passes; ++p) {
				bake_run_proj(b0, b0, src, env, sobol, scramble, rank, env, dst, 5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &t);
				gpu_execute_and_wait();
				gpu_texture_t *tmp = src;
				src                = dst;
				dst                = tmp;
			}
			bake_copy_sub(tex, src, t.lx0, t.ly0, t.core_w, t.core_h, t.core_x, t.core_y, false);
		}
	}
	gpu_execute_and_wait();
}

static void bake_tile_blit_to_cpu(u8 *dst_rgba, gpu_texture_t *src_tex, gpu_texture_t *tile32, const bake_tile_t *t) {
	if (dst_rgba == NULL || src_tex == NULL || tile32 == NULL || t == NULL) {
		return;
	}
	if (src_tex != tile32) {
		bake_copy_full(tile32, src_tex);
		gpu_execute_and_wait();
	}
	buffer_t *pix = gpu_get_texture_pixels(tile32);
	if (pix == NULL || pix->buffer == NULL) {
		return;
	}
	const u8 *src_rgba = pix->buffer;
	i32       tw       = tile32->width;
	i32       fw       = t->full_w;
	for (i32 y = 0; y < t->core_h; ++y) {
		const u8 *srow = src_rgba + ((size_t)(t->ly0 + y) * (size_t)tw + (size_t)t->lx0) * 4;
		u8       *drow = dst_rgba + ((size_t)(t->core_y + y) * (size_t)fw + (size_t)t->core_x) * 4;
		for (i32 x = 0; x < t->core_w; ++x) {
			if (srow[x * 4 + 3] >= 128) {
				drow[x * 4 + 0] = srow[x * 4 + 0];
				drow[x * 4 + 1] = srow[x * 4 + 1];
				drow[x * 4 + 2] = srow[x * 4 + 2];
				drow[x * 4 + 3] = 255;
			}
		}
	}
}

static bool bake_pad_pixel_from_3x3(u8 *rgba, i32 w, i32 h, i32 x, i32 y) {
	i32 y0 = y > 0 ? y - 1 : 0;
	i32 y1 = y < h - 1 ? y + 1 : h - 1;
	i32 x0 = x > 0 ? x - 1 : 0;
	i32 x1 = x < w - 1 ? x + 1 : w - 1;
	u32 sr = 0, sg = 0, sb = 0, cnt = 0;
	for (i32 ny = y0; ny <= y1; ++ny) {
		const u8 *nrow = rgba + (size_t)ny * (size_t)w * 4;
		for (i32 nx = x0; nx <= x1; ++nx) {
			size_t nidx = (size_t)nx * 4;
			if (nrow[nidx + 3] >= 128) {
				sr += nrow[nidx + 0];
				sg += nrow[nidx + 1];
				sb += nrow[nidx + 2];
				cnt++;
			}
		}
	}
	if (cnt == 0) {
		return false;
	}
	size_t idx    = ((size_t)y * (size_t)w + (size_t)x) * 4;
	rgba[idx + 0] = (u8)((sr + (cnt >> 1)) / cnt);
	rgba[idx + 1] = (u8)((sg + (cnt >> 1)) / cnt);
	rgba[idx + 2] = (u8)((sb + (cnt >> 1)) / cnt);
	rgba[idx + 3] = 1;
	return true;
}

static void bake_pad_rgba_cpu(u8 *rgba, i32 w, i32 h, i32 passes) {
	if (rgba == NULL || w <= 0 || h <= 0 || passes <= 0) {
		return;
	}
	size_t total = (size_t)w * (size_t)h;
	size_t fcap  = (size_t)(w + h) * 8;
	if (fcap < 1024) {
		fcap = 1024;
	}
	if (fcap > total) {
		fcap = total;
	}
	u32   *front  = malloc(fcap * sizeof(u32));
	size_t flen   = 0;
	size_t stride = (size_t)w * 4;

	for (i32 y = 0; y < h; ++y) {
		u8 *row = rgba + (size_t)y * stride;
		for (i32 x = 0; x < w; ++x) {
			size_t x4 = (size_t)x * 4;
			if (row[x4 + 3] != 0) {
				continue;
			}
			if (x > 0 && x < w - 1 && y > 0 && y < h - 1) {
				const u8 *rm = row - stride;
				const u8 *rp = row + stride;
				if (((rm[x4 - 1] | rm[x4 + 3] | rm[x4 + 7] | row[x4 - 1] | row[x4 + 7] | rp[x4 - 1] | rp[x4 + 3] | rp[x4 + 7]) & 0x80) == 0) {
					continue;
				}
			}
			if (bake_pad_pixel_from_3x3(rgba, w, h, x, y)) {
				if (flen >= fcap) {
					fcap  = fcap * 2;
					front = realloc(front, fcap * sizeof(u32));
				}
				front[flen++] = (u32)((size_t)y * (size_t)w + (size_t)x);
			}
		}
	}
	if (flen == 0) {
		free(front);
		return;
	}
	for (size_t i = 0; i < flen; ++i) {
		rgba[(size_t)front[i] * 4 + 3] = 255;
	}

	size_t ncap       = fcap;
	u32   *next_front = malloc(ncap * sizeof(u32));
	for (i32 p = 1; p < passes && flen > 0; ++p) {
		size_t nlen = 0;
		for (size_t fi = 0; fi < flen; ++fi) {
			u32 fpos = front[fi];
			i32 fx   = (i32)(fpos % (u32)w);
			i32 fy   = (i32)(fpos / (u32)w);
			i32 cy0  = fy > 0 ? fy - 1 : 0;
			i32 cy1  = fy < h - 1 ? fy + 1 : h - 1;
			i32 cx0  = fx > 0 ? fx - 1 : 0;
			i32 cx1  = fx < w - 1 ? fx + 1 : w - 1;
			for (i32 cy = cy0; cy <= cy1; ++cy) {
				for (i32 cx = cx0; cx <= cx1; ++cx) {
					u32    cpos = (u32)((size_t)cy * (size_t)w + (size_t)cx);
					size_t cidx = (size_t)cpos * 4;
					if (rgba[cidx + 3] != 0) {
						continue;
					}
					if (bake_pad_pixel_from_3x3(rgba, w, h, cx, cy)) {
						if (nlen >= ncap) {
							ncap       = ncap * 2;
							next_front = realloc(next_front, ncap * sizeof(u32));
						}
						next_front[nlen++] = cpos;
					}
				}
			}
		}
		for (size_t i = 0; i < nlen; ++i) {
			rgba[(size_t)next_front[i] * 4 + 3] = 255;
		}
		u32   *tmp_ptr = front;
		size_t tmp_cap = fcap;
		front          = next_front;
		fcap           = ncap;
		next_front     = tmp_ptr;
		ncap           = tmp_cap;
		flen           = nlen;
	}
	free(next_front);
	free(front);
}

typedef struct bake_map_desc {
	u32         flag;
	const char *name;
} bake_map_desc_t;

static const bake_map_desc_t bake_map_descs[8] = {
    {BAKE_MAP_NORMAL, "Baked_Normal"},       {BAKE_MAP_AO, "Baked_AO"},
    {BAKE_MAP_CURVATURE, "Baked_Curvature"}, {BAKE_MAP_HEIGHT, "Baked_Height"},
    {BAKE_MAP_THICKNESS, "Baked_Thickness"}, {BAKE_MAP_BENT_NORMAL, "Baked_BentNormal"},
    {BAKE_MAP_OBJECTID, "Baked_ObjectID"},   {BAKE_MAP_MATERIALID, "Baked_MaterialID"},
};

static char *bake_extract_stem(const char *path) {
	if (path == NULL || path[0] == '\0') {
		return "Project";
	}
	i32 sep1  = string_last_index_of((char *)path, "/");
	i32 sep2  = string_last_index_of((char *)path, "\\");
	i32 sep   = sep1 > sep2 ? sep1 : sep2;
	i32 dot   = string_last_index_of((char *)path, ".");
	i32 start = sep >= 0 ? sep + 1 : 0;
	i32 end   = (dot > start) ? dot : string_length((char *)path);
	if (end <= start) {
		return "Project";
	}
	return substring((char *)path, start, end);
}

static char *bake_extract_dir(const char *path) {
	if (path == NULL || path[0] == '\0') {
		return NULL;
	}
	i32 sep1 = string_last_index_of((char *)path, "/");
	i32 sep2 = string_last_index_of((char *)path, "\\");
	i32 sep  = sep1 > sep2 ? sep1 : sep2;
	if (sep <= 0) {
		return NULL;
	}
	return substring((char *)path, 0, sep);
}

static char *bake_resolve_output_path(const char *map_name) {
	char *fp    = (g_project != NULL && g_project->_ != NULL) ? g_project->_->filepath : NULL;
	char *mesh0 = (g_project != NULL && g_project->mesh_assets != NULL && g_project->mesh_assets->length > 0) ? g_project->mesh_assets->buffer[0] : NULL;
	char *stem  = "Project";
	if (fp != NULL && !string_equals(fp, "")) {
		stem = bake_extract_stem(fp);
	}
	else if (mesh0 != NULL && !string_equals(mesh0, "")) {
		stem = bake_extract_stem(mesh0);
	}

	char *dir = NULL;
	if (bake_output_dir[0] != '\0') {
		dir = bake_output_dir;
	}
	else if (fp != NULL && !string_equals(fp, "")) {
		dir = bake_extract_dir(fp);
	}
	else if (mesh0 != NULL && !string_equals(mesh0, "") && iron_file_exists(mesh0)) {
		dir = bake_extract_dir(mesh0);
	}
	if (dir == NULL || dir[0] == '\0') {
		dir = (char *)iron_internal_save_path();
	}

	char *clean_dir = string_copy(dir);
	i32   dlen      = string_length(clean_dir);
	while (dlen > 1 && (clean_dir[dlen - 1] == '/' || clean_dir[dlen - 1] == '\\')) {
		clean_dir[--dlen] = '\0';
	}
	char *out = string("%s%s%s_%s.png", clean_dir, PATH_SEP, stem, (char *)map_name);
	free(clean_dir);
	return out;
}

static asset_t *bake_find_map_asset(const char *map_name) {
	if (g_project == NULL || g_project->_ == NULL || g_project->_->assets == NULL) {
		return NULL;
	}
	char *suf = string_tmp("_%s.png", (char *)map_name);
	char *ex  = string_tmp("%s.png", (char *)map_name);
	for (i32 i = 0; i < g_project->_->assets->length; ++i) {
		asset_t *a = g_project->_->assets->buffer[i];
		if (a == NULL) {
			continue;
		}
		if (a->name != NULL && (ends_with(a->name, suf) || string_equals(a->name, ex))) {
			return a;
		}
		if (a->file != NULL && (ends_with(a->file, suf) || string_equals(a->file, ex))) {
			return a;
		}
	}
	return NULL;
}

static bool bake_load_prev_map_into_rgba(const char *map_name, u8 *dst_rgba, i32 w, i32 h) {
	if (dst_rgba == NULL || w <= 0 || h <= 0) {
		return false;
	}
	memset(dst_rgba, 0, (size_t)w * (size_t)h * 4);
	asset_t *a = bake_find_map_asset(map_name);
	if (a == NULL) {
		return false;
	}
	buffer_t *png_bytes = NULL;
	bool      own_bytes = false;
	if (g_project->packed_assets != NULL) {
		for (i32 i = 0; i < g_project->packed_assets->length; ++i) {
			packed_asset_t *pa = g_project->packed_assets->buffer[i];
			if (pa != NULL && pa->name != NULL && a->file != NULL && string_equals(pa->name, a->file)) {
				png_bytes = pa->bytes;
				break;
			}
		}
	}
	if (png_bytes == NULL && a->file != NULL && iron_file_exists(a->file)) {
		png_bytes = iron_load_blob(a->file);
		own_bytes = (png_bytes != NULL);
	}
	bool loaded = false;
	if (png_bytes != NULL) {
		iron_image_pixels_t pix;
		if (iron_decode_image(png_bytes, ".png", &pix)) {
			if (pix.width == w && pix.height == h) {
				memcpy(dst_rgba, pix.data, (size_t)w * (size_t)h * 4);
			}
			else if (pix.width > 0 && pix.height > 0) {
				for (i32 y = 0; y < h; ++y) {
					i32       sy   = (i32)(((i64)y * pix.height) / h);
					const u8 *srow = pix.data + (size_t)sy * (size_t)pix.width * 4;
					u8       *drow = dst_rgba + (size_t)y * (size_t)w * 4;
					for (i32 x = 0; x < w; ++x) {
						i32 sx = (i32)(((i64)x * pix.width) / w);
						memcpy(drow + (size_t)x * 4, srow + (size_t)sx * 4, 4);
					}
				}
			}
			free(pix.data);
			loaded = true;
		}
	}
	if (own_bytes) {
		iron_delete_blob(png_bytes);
	}
	return loaded;
}

static void bake_upload_rgba_to_rt_tiled(gpu_texture_t *dst_rt, const u8 *rgba, i32 w, i32 h) {
	if (dst_rt == NULL || rgba == NULL || dst_rt->width != w || dst_rt->height != h) {
		return;
	}
	i32 tiles_x = (w + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;
	i32 tiles_y = (h + BAKE_TILE_MAX - 1) / BAKE_TILE_MAX;
	if (tiles_x <= 1 && tiles_y <= 1) {
		buffer_t       wrap = {.buffer = (u8 *)rgba, .length = (size_t)w * (size_t)h * 4, .capacity = (size_t)w * (size_t)h * 4};
		gpu_texture_t *raw  = gpu_create_texture_from_bytes_raw(&wrap, w, h, GPU_TEXTURE_FORMAT_RGBA32);
		bake_copy_full(dst_rt, raw);
		gpu_execute_and_wait();
		gpu_delete_texture(raw);
		gpu_cleanup();
		return;
	}
	u8 *tile_buf = malloc((size_t)BAKE_TILE_MAX * (size_t)BAKE_TILE_MAX * 4);
	for (i32 ty = 0; ty < tiles_y; ++ty) {
		for (i32 tx = 0; tx < tiles_x; ++tx) {
			i32 cx = tx * BAKE_TILE_MAX;
			i32 cy = ty * BAKE_TILE_MAX;
			i32 cw = (w - cx) < BAKE_TILE_MAX ? (w - cx) : BAKE_TILE_MAX;
			i32 ch = (h - cy) < BAKE_TILE_MAX ? (h - cy) : BAKE_TILE_MAX;
			for (i32 y = 0; y < ch; ++y) {
				memcpy(tile_buf + (size_t)y * (size_t)cw * 4, rgba + ((size_t)(cy + y) * (size_t)w + (size_t)cx) * 4, (size_t)cw * 4);
			}
			buffer_t       wrap = {.buffer = tile_buf, .length = (size_t)cw * (size_t)ch * 4, .capacity = (size_t)cw * (size_t)ch * 4};
			gpu_texture_t *raw  = gpu_create_texture_from_bytes_raw(&wrap, cw, ch, GPU_TEXTURE_FORMAT_RGBA32);
			bake_copy_sub(dst_rt, raw, 0, 0, cw, ch, cx, cy, false);
			gpu_execute_and_wait();
			gpu_delete_texture(raw);
			gpu_cleanup();
		}
	}
	free(tile_buf);
}

static bool bake_load_prev_map_into_rt(const char *map_name, gpu_texture_t *dst_rt) {
	if (dst_rt == NULL) {
		return false;
	}
	i32  w      = dst_rt->width;
	i32  h      = dst_rt->height;
	u8  *rgba   = malloc((size_t)w * (size_t)h * 4);
	bool loaded = bake_load_prev_map_into_rgba(map_name, rgba, w, h);
	if (loaded) {
		bake_upload_rgba_to_rt_tiled(dst_rt, rgba, w, h);
	}
	else {
		draw_begin(dst_rt, true, 0x00000000);
		draw_end();
	}
	free(rgba);
	return loaded;
}

static void bake_save_rgba_to_disk_and_assets(u32 map_flag, const char *map_name, u8 *rgba, i32 w, i32 h) {
	if (rgba == NULL || w <= 0 || h <= 0 || g_project == NULL || g_project->_ == NULL) {
		return;
	}
	size_t total = (size_t)w * (size_t)h;
	u8     nr = 0, ng = 0, nb = 0;
	if (map_flag == BAKE_MAP_NORMAL || map_flag == BAKE_MAP_BENT_NORMAL) {
		nr = 128;
		ng = 128;
		nb = 255;
	}
	else if (map_flag == BAKE_MAP_AO) {
		nr = 255;
		ng = 255;
		nb = 255;
	}
	else if (map_flag == BAKE_MAP_CURVATURE || map_flag == BAKE_MAP_HEIGHT) {
		nr = 128;
		ng = 128;
		nb = 128;
	}
	for (size_t p = 0; p < total; ++p) {
		if (rgba[p * 4 + 3] < 128) {
			rgba[p * 4 + 0] = nr;
			rgba[p * 4 + 1] = ng;
			rgba[p * 4 + 2] = nb;
		}
		rgba[p * 4 + 3] = 255;
	}

	buffer_t  rgba_view = {.buffer = rgba, .length = total * 4, .capacity = total * 4};
	buffer_t *png_bytes = iron_encode_png(&rgba_view, w, h, 0);
	char     *file_path = bake_resolve_output_path(map_name);
	iron_file_save_bytes(file_path, png_bytes, png_bytes->length);
	gpu_texture_t *asset_img = gpu_create_texture_from_bytes(&rgba_view, w, h, GPU_TEXTURE_FORMAT_RGBA32);

	i32   sep      = string_last_index_of(file_path, PATH_SEP);
	char *basename = sep >= 0 ? string_copy(file_path + sep + 1) : string_copy(file_path);

	if (g_project->packed_assets == NULL) {
		g_project->packed_assets = any_array_create_from_raw((void *[]){}, 0);
	}
	asset_t *asset = bake_find_map_asset(map_name);
	if (asset != NULL) {
		char *old_file = asset->file;
		char *suf      = string_tmp("_%s.png", (char *)map_name);
		for (i32 i = g_project->packed_assets->length - 1; i >= 0; --i) {
			packed_asset_t *pa = g_project->packed_assets->buffer[i];
			if (pa != NULL && pa->name != NULL &&
			    ((old_file != NULL && string_equals(pa->name, old_file)) || string_equals(pa->name, file_path) || ends_with(pa->name, suf))) {
				array_splice(g_project->packed_assets, i, 1);
				if (pa->bytes != NULL) {
					array_free(pa->bytes);
					free(pa->bytes);
				}
				free(pa->name);
				free(pa);
			}
		}
		if (old_file != NULL && any_map_get(data_cached_textures, old_file) != NULL) {
			data_delete_texture(old_file);
		}
		else if (asset->image != NULL) {
			gpu_delete_texture(asset->image);
		}
		asset->file  = file_path;
		asset->name  = basename;
		asset->image = asset_img;
	}
	else {
		asset        = calloc(1, sizeof(asset_t));
		asset->name  = basename;
		asset->file  = file_path;
		asset->id    = g_project->_->next_asset_id++;
		asset->image = asset_img;
		any_array_push(g_project->_->assets, asset);
		if (g_context->texture == NULL) {
			g_context->texture = asset;
		}
	}
	any_map_set(data_cached_textures, file_path, asset_img);

	packed_asset_t *pa = calloc(1, sizeof(packed_asset_t));
	pa->name           = string_copy(file_path);
	pa->bytes          = png_bytes;
	any_array_push(g_project->packed_assets, pa);

	ui_dock_redraw(TAB_AREA_STATUS);
	if (ui_view2d_show) {
		ui_view2d_hwnd->redraws = 2;
	}
}

static void bake_save_map_to_disk_and_assets(u32 map_flag, const char *map_name, gpu_texture_t *src_rt, bool src_persistent) {
	if (src_rt == NULL || g_project == NULL || g_project->_ == NULL) {
		return;
	}
	i32            w       = src_rt->width;
	i32            h       = src_rt->height;
	gpu_texture_t *tmp32   = NULL;
	gpu_texture_t *read_rt = src_rt;
	if (src_rt->format != GPU_TEXTURE_FORMAT_RGBA32) {
		tmp32 = gpu_create_render_target(w, h, GPU_TEXTURE_FORMAT_RGBA32);
		bake_copy_full(tmp32, src_rt);
		gpu_execute_and_wait();
		read_rt = tmp32;
	}
	buffer_t *pixels   = gpu_get_texture_pixels(read_rt);
	size_t    total    = (size_t)w * (size_t)h;
	u8       *rgba     = pixels->buffer;
	bool      own_rgba = false;
	if (tmp32 == NULL && src_persistent) {
		rgba = malloc(total * 4);
		memcpy(rgba, pixels->buffer, total * 4);
		own_rgba = true;
	}
	bake_save_rgba_to_disk_and_assets(map_flag, map_name, rgba, w, h);
	if (own_rgba) {
		free(rgba);
	}
	if (tmp32 != NULL) {
		gpu_delete_texture(tmp32);
	}
}

static void bake_groups_exec_next_frame(void *_) {
	if (!bake_pending) {
		return;
	}
	bake_pending = false;
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0 || bake_maps_mask == 0) {
		return;
	}
	if (g_project == NULL || g_project->_ == NULL || g_project->_->paint_objects == NULL) {
		return;
	}

	bool full_bake           = bake_pending_full;
	u64  grp_mask            = bake_pending_group_mask;
	bool only_normal         = (bake_pending_quick || bake_pending_only_normal) && (bake_maps_mask & BAKE_MAP_NORMAL) != 0;
	bool quick_only          = bake_pending_quick && (bake_maps_mask & BAKE_MAP_NORMAL) != 0;
	bake_pending_only_normal = false;

	i32 active_count = 0;
	for (i32 i = 0; i < bake_groups->length; ++i) {
		if (!full_bake && (i >= 64 || (grp_mask & (1ULL << i)) == 0)) {
			continue;
		}
		bake_group_t *g = bake_groups->buffer[i];
		if (!g->enabled || g->lp_uids->length == 0 || g->hp_uids->length == 0) {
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

	i32  res_x          = config_get_texture_res_x();
	i32  res_y          = config_get_texture_res_y();
	i32  bake_w         = (quick_only && res_x > 4096) ? 4096 : res_x;
	i32  bake_h         = (quick_only && res_y > 4096) ? 4096 : res_y;
	i32  tile_w         = bake_w > BAKE_TILE_MAX ? (BAKE_TILE_MAX + BAKE_TILE_HALO * 2) : bake_w;
	i32  tile_h         = bake_h > BAKE_TILE_MAX ? (BAKE_TILE_MAX + BAKE_TILE_HALO * 2) : bake_h;
	u32  effective_mask = only_normal ? BAKE_MAP_NORMAL : bake_maps_mask;
	bool layers_changed = false;
	bool need_denoise   = !quick_only && ((effective_mask & (BAKE_MAP_AO | BAKE_MAP_BENT_NORMAL | BAKE_MAP_THICKNESS)) != 0);

	if (!quick_only && full_bake) {
		bake_invalidate_tlas();
	}

	render_target_t *prev_bt0 = any_map_get(render_path_render_targets, "baketex0");
	if (prev_bt0 != NULL && (prev_bt0->width != tile_w || prev_bt0->height != tile_h)) {
		bake_release_temp_targets();
	}

	// Pre-resize control maps before allocating tile G-buffers so old control textures are freed first
	bake_groups_get_skew_map();
	bake_groups_get_offset_map();

	gpu_execute_and_wait();
	gpu_cleanup();
	bake_ensure_targets(tile_w, tile_h, bake_skew_layer != NULL, need_denoise);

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
	gpu_texture_t *sobol    = data_get_texture("bnoise_sobol.k");
	gpu_texture_t *scramble = data_get_texture("bnoise_scramble.k");
	gpu_texture_t *rank     = data_get_texture("bnoise_rank.k");

	// Save context and mesh visibility
	bool  saved_merged = g_context->merged_object != NULL && g_context->merged_object->base->visible;
	bool *saved_vis    = malloc((size_t)g_project->_->paint_objects->length * sizeof(bool));
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		saved_vis[i] = ((mesh_object_t *)g_project->_->paint_objects->buffer[i])->base->visible;
	}

	gpu_texture_t *quick_nor_rt        = NULL;
	bool           nor_preview_created = false;
	u8            *map_cpu[8]          = {0};
	if (quick_only) {
		if (bake_normal_preview_rt != NULL && (bake_normal_preview_rt->width != bake_w || bake_normal_preview_rt->height != bake_h)) {
			gpu_delete_texture(bake_normal_preview_rt);
			bake_normal_preview_rt = NULL;
			gpu_cleanup();
		}
		if (bake_normal_preview_rt == NULL) {
			bake_normal_preview_rt = gpu_create_render_target(bake_w, bake_h, GPU_TEXTURE_FORMAT_RGBA32);
			nor_preview_created    = true;
			asset_t *prev_nor      = !full_bake ? bake_find_map_asset("Baked_Normal") : NULL;
			if (prev_nor != NULL && prev_nor->image != NULL) {
				bake_copy_full(bake_normal_preview_rt, prev_nor->image);
				gpu_execute_and_wait();
			}
			else if (full_bake || !bake_load_prev_map_into_rt("Baked_Normal", bake_normal_preview_rt)) {
				draw_begin(bake_normal_preview_rt, true, 0x00000000);
				draw_end();
			}
		}
		else if (full_bake) {
			draw_begin(bake_normal_preview_rt, true, 0x00000000);
			draw_end();
		}
		quick_nor_rt = bake_normal_preview_rt;
	}
	else {
		for (i32 m = 0; m < 8; ++m) {
			if ((effective_mask & bake_map_descs[m].flag) == 0) {
				continue;
			}
			map_cpu[m] = malloc((size_t)bake_w * (size_t)bake_h * 4);
			if (full_bake) {
				memset(map_cpu[m], 0, (size_t)bake_w * (size_t)bake_h * 4);
			}
			else {
				bake_load_prev_map_into_rgba(bake_map_descs[m].name, map_cpu[m], bake_w, bake_h);
			}
		}
	}

	// Execute isolated per-group tiled raytraced bake
	for (i32 i = 0; i < bake_groups->length; ++i) {
		if (!full_bake && (i >= 64 || (grp_mask & (1ULL << i)) == 0)) {
			continue;
		}
		bake_group_t *g = bake_groups->buffer[i];
		if (!g->enabled || g->lp_uids->length == 0 || g->hp_uids->length == 0) {
			continue;
		}
		bake_exec_group(g, i, effective_mask, quick_only, bake_w, bake_h, tile_w, tile_h, saved_envmap, sobol, scramble, rank, quick_nor_rt, map_cpu[0],
		                map_cpu[1], map_cpu[2], map_cpu[3], map_cpu[4], map_cpu[5], map_cpu[6], map_cpu[7]);
		if ((bake_w >= 4096 || bake_h >= 4096) && !quick_only) {
			gpu_cleanup();
		}
	}

	// Restore scene visibility
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		((mesh_object_t *)g_project->_->paint_objects->buffer[i])->base->visible = saved_vis[i];
	}
	free(saved_vis);
	if (g_context->merged_object != NULL) {
		g_context->merged_object->base->visible = saved_merged;
	}

	i32 pad_n = quick_only ? (full_bake ? 4 : 2) : ((bake_w >= 4096 || bake_h >= 4096) ? 12 : 8);

	if (quick_only) {
		render_target_t *baketex0 = any_map_get(render_path_render_targets, "baketex0");
		render_target_t *baketex1 = any_map_get(render_path_render_targets, "baketex1");
		render_target_t *baketex2 = any_map_get(render_path_render_targets, "baketex2");
		if (baketex0 != NULL && baketex1 != NULL && baketex2 != NULL && quick_nor_rt != NULL) {
			bake_pad_texture_tiled(quick_nor_rt, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, pad_n, tile_w,
			                       tile_h);
		}
		if (bake_paint_mode == BAKE_PAINT_NORMAL) {
			bake_release_temp_targets();
		}
		if (nor_preview_created) {
			layers_changed = true;
		}
		bake_normal_dirty_for_disk = true;
		bake_normal_dirty_mask |= full_bake ? ~0ULL : grp_mask;
	}
	else {
		if (!(bake_paint_mode != BAKE_PAINT_NORMAL && bake_auto_rebake)) {
			bake_invalidate_tlas();
		}
		bake_release_temp_targets();
		i32 saved_maps = 0;
		for (i32 m = 0; m < 8; ++m) {
			if (map_cpu[m] == NULL) {
				continue;
			}
			bake_pad_rgba_cpu(map_cpu[m], bake_w, bake_h, pad_n);
			bake_save_rgba_to_disk_and_assets(bake_map_descs[m].flag, bake_map_descs[m].name, map_cpu[m], bake_w, bake_h);
			if (m == 0) {
				if (bake_normal_preview_rt != NULL) {
					asset_t *a = bake_find_map_asset("Baked_Normal");
					if (a != NULL && a->image != NULL) {
						bake_copy_full(bake_normal_preview_rt, a->image);
						gpu_execute_and_wait();
					}
				}
				if (bake_tab_active || bake_keep_normal_layer) {
					layers_changed = true;
				}
			}
			free(map_cpu[m]);
			map_cpu[m] = NULL;
			gpu_cleanup();
			if (m == 0) {
				bake_normal_dirty_for_disk = false;
				bake_normal_dirty_mask     = 0;
			}
			saved_maps++;
		}
		bake_refresh_fill_layers_for_mask(effective_mask);
		console_info(string("Bake Groups: baked %d map(s) across %d group(s) -> Textures & disk.", saved_maps, active_count));
	}

	if (layers_changed) {
		make_material_parse_mesh_material();
	}
	render_path_raytrace_ready   = false;
	render_path_raytrace_is_bake = false;
	if (!quick_only || layers_changed) {
		g_context->layers_preview_dirty = true;
	}
	g_context->ddirty  = 3;
	g_context->rtdirty = 1;
	ui_dock_redraw(TAB_AREA_SIDEBAR0);

	if (was_gpu_in_use) {
		draw_begin(saved_draw_cur, false, 0);
	}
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
	bake_pending             = true;
	bake_pending_quick       = quick;
	bake_pending_only_normal = false;
	bake_pending_full        = true;
	bake_pending_group_mask  = ~0ULL;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
}

static void bake_groups_bake_mask_ex(u64 mask, bool quick) {
	bake_groups_validate();
	if (bake_groups == NULL || mask == 0 || bake_pending) {
		return;
	}
	bake_pending             = true;
	bake_pending_quick       = quick;
	bake_pending_only_normal = false;
	bake_pending_full        = false;
	bake_pending_group_mask  = mask;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
}

static void bake_groups_bake_group_ex(i32 index, bool quick) {
	if (index < 0 || index >= 64) {
		bake_groups_bake_all_ex(quick);
		return;
	}
	bake_groups_bake_mask_ex(1ULL << index, quick);
}

void bake_groups_bake_all(void) {
	bake_groups_bake_all_ex(false);
}

void bake_groups_bake_group(i32 index) {
	bake_groups_bake_group_ex(index, false);
}

typedef struct bake_uv_norm_slot {
	i16 px;
	i16 py;
	i16 pz;
	i16 tx;
	i16 ty;
	i16 ref_nx;
	i16 ref_ny;
	i16 ref_nz;
	f32 nx;
	f32 ny;
	f32 nz;
	u8  used;
	u8  has_ref;
	u8  has_split;
} bake_uv_norm_slot_t;

static bake_uv_norm_slot_t *bake_uv_norm_find_or_insert(bake_uv_norm_slot_t *tbl, u32 mask, i16 px, i16 py, i16 pz, i16 tx, i16 ty) {
	u64 h   = bake_pos_key(px, py, pz) ^ (((u64)(u16)tx << 16) | (u64)(u16)ty) * 0x9E3779B97F4A7C15ULL;
	u32 idx = bake_hash_u64(h) & mask;
	while (tbl[idx].used && (tbl[idx].px != px || tbl[idx].py != py || tbl[idx].pz != pz || tbl[idx].tx != tx || tbl[idx].ty != ty)) {
		idx = (idx + 1) & mask;
	}
	if (!tbl[idx].used) {
		tbl[idx].px        = px;
		tbl[idx].py        = py;
		tbl[idx].pz        = pz;
		tbl[idx].tx        = tx;
		tbl[idx].ty        = ty;
		tbl[idx].ref_nx    = 0;
		tbl[idx].ref_ny    = 0;
		tbl[idx].ref_nz    = 0;
		tbl[idx].nx        = 0.0f;
		tbl[idx].ny        = 0.0f;
		tbl[idx].nz        = 0.0f;
		tbl[idx].used      = 1;
		tbl[idx].has_ref   = 0;
		tbl[idx].has_split = 0;
	}
	return &tbl[idx];
}

void bake_groups_sync_lp_normals_to_uvs(void) {
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0) {
		return;
	}

	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}

	mesh_data_t **done_mds    = NULL;
	i32           done_count  = 0;
	i32           done_cap    = 0;
	i32           updated_cnt = 0;

	for (i32 gi = 0; gi < bake_groups->length; ++gi) {
		bake_group_t *g = bake_groups->buffer[gi];
		for (i32 li = 0; li < g->lp_uids->length; ++li) {
			mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[li]);
			if (!bake_groups_is_valid_mesh(lp)) {
				continue;
			}
			mesh_data_t *md   = lp->data;
			bool         seen = false;
			for (i32 d = 0; d < done_count; ++d) {
				if (done_mds[d] == md) {
					seen = true;
					break;
				}
			}
			if (seen) {
				continue;
			}
			if (done_count >= done_cap) {
				done_cap = done_cap == 0 ? 16 : done_cap * 2;
				done_mds = realloc(done_mds, (size_t)done_cap * sizeof(mesh_data_t *));
			}
			done_mds[done_count++] = md;

			vertex_array_t *pos_va = mesh_data_get_vertex_array(md, "pos");
			vertex_array_t *nor_va = mesh_data_get_vertex_array(md, "nor");
			vertex_array_t *tex_va = mesh_data_get_vertex_array(md, "tex");
			if (pos_va == NULL || nor_va == NULL || tex_va == NULL || md->index_array == NULL || md->index_array->length < 3) {
				continue;
			}
			i32        num_verts = pos_va->values->length / 4;
			i32        tri_count = md->index_array->length / 3;
			i16       *pos_buf   = pos_va->values->buffer;
			i16       *nor_buf   = nor_va->values->buffer;
			const i16 *tex_buf   = tex_va->values->buffer;
			const u32 *ind_buf   = md->index_array->buffer;
			if (num_verts <= 0 || tri_count <= 0) {
				continue;
			}

			u32 tbl_size = 64;
			while (tbl_size < (u32)num_verts * 2) {
				tbl_size <<= 1;
			}
			u32                  mask            = tbl_size - 1;
			bake_uv_norm_slot_t *tbl             = calloc(tbl_size, sizeof(bake_uv_norm_slot_t));
			bool                 mesh_has_splits = false;

			// Pass 1: detect actual hard-edge normal splits inside UV islands; preserve smooth quad/FBX normals
			for (i32 v = 0; v < num_verts; ++v) {
				bake_uv_norm_slot_t *sl =
				    bake_uv_norm_find_or_insert(tbl, mask, pos_buf[v * 4 + 0], pos_buf[v * 4 + 1], pos_buf[v * 4 + 2], tex_buf[v * 2 + 0], tex_buf[v * 2 + 1]);
				i16 nx = nor_buf[v * 2 + 0];
				i16 ny = nor_buf[v * 2 + 1];
				i16 nz = pos_buf[v * 4 + 3];
				if (!sl->has_ref) {
					sl->ref_nx  = nx;
					sl->ref_ny  = ny;
					sl->ref_nz  = nz;
					sl->has_ref = 1;
				}
				else if (!sl->has_split && (abs((i32)nx - (i32)sl->ref_nx) > 2 || abs((i32)ny - (i32)sl->ref_ny) > 2 || abs((i32)nz - (i32)sl->ref_nz) > 2)) {
					sl->has_split   = 1;
					mesh_has_splits = true;
				}
			}

			if (!mesh_has_splits) {
				free(tbl);
				continue;
			}

			// Pass 2: accumulate angle-weighted existing normals ONLY for split vertices inside UV islands
			for (i32 t = 0; t < tri_count; ++t) {
				u32 i0 = ind_buf[t * 3 + 0];
				u32 i1 = ind_buf[t * 3 + 1];
				u32 i2 = ind_buf[t * 3 + 2];
				if ((i32)i0 >= num_verts || (i32)i1 >= num_verts || (i32)i2 >= num_verts) {
					continue;
				}
				bake_uv_norm_slot_t *sl[3] = {
				    bake_uv_norm_find_or_insert(tbl, mask, pos_buf[i0 * 4 + 0], pos_buf[i0 * 4 + 1], pos_buf[i0 * 4 + 2], tex_buf[i0 * 2 + 0],
				                                tex_buf[i0 * 2 + 1]),
				    bake_uv_norm_find_or_insert(tbl, mask, pos_buf[i1 * 4 + 0], pos_buf[i1 * 4 + 1], pos_buf[i1 * 4 + 2], tex_buf[i1 * 2 + 0],
				                                tex_buf[i1 * 2 + 1]),
				    bake_uv_norm_find_or_insert(tbl, mask, pos_buf[i2 * 4 + 0], pos_buf[i2 * 4 + 1], pos_buf[i2 * 4 + 2], tex_buf[i2 * 2 + 0],
				                                tex_buf[i2 * 2 + 1]),
				};
				if (!sl[0]->has_split && !sl[1]->has_split && !sl[2]->has_split) {
					continue;
				}

				f32 p0x = pos_buf[i0 * 4 + 0] / 32767.0f, p0y = pos_buf[i0 * 4 + 1] / 32767.0f, p0z = pos_buf[i0 * 4 + 2] / 32767.0f;
				f32 p1x = pos_buf[i1 * 4 + 0] / 32767.0f, p1y = pos_buf[i1 * 4 + 1] / 32767.0f, p1z = pos_buf[i1 * 4 + 2] / 32767.0f;
				f32 p2x = pos_buf[i2 * 4 + 0] / 32767.0f, p2y = pos_buf[i2 * 4 + 1] / 32767.0f, p2z = pos_buf[i2 * 4 + 2] / 32767.0f;
				f32 e10x = p1x - p0x, e10y = p1y - p0y, e10z = p1z - p0z;
				f32 e20x = p2x - p0x, e20y = p2y - p0y, e20z = p2z - p0z;
				f32 e21x = p2x - p1x, e21y = p2y - p1y, e21z = p2z - p1z;
				f32 fnx = e10y * e20z - e10z * e20y;
				f32 fny = e10z * e20x - e10x * e20z;
				f32 fnz = e10x * e20y - e10y * e20x;
				f32 fl  = sqrtf(fnx * fnx + fny * fny + fnz * fnz);
				if (fl <= 1e-10f) {
					continue;
				}
				fnx /= fl;
				fny /= fl;
				fnz /= fl;

				f32 ang[3];
				bake_tri_corner_angles(e10x, e10y, e10z, e20x, e20y, e20z, e21x, e21y, e21z, ang);
				u32 ids[3] = {i0, i1, i2};
				for (i32 k = 0; k < 3; ++k) {
					if (!sl[k]->has_split) {
						continue;
					}
					u32 vi  = ids[k];
					f32 cnx = nor_buf[vi * 2 + 0] / 32767.0f;
					f32 cny = nor_buf[vi * 2 + 1] / 32767.0f;
					f32 cnz = pos_buf[vi * 4 + 3] / 32767.0f;
					f32 cnl = sqrtf(cnx * cnx + cny * cny + cnz * cnz);
					if (cnl > 1e-6f) {
						cnx /= cnl;
						cny /= cnl;
						cnz /= cnl;
					}
					else {
						cnx = fnx;
						cny = fny;
						cnz = fnz;
					}
					sl[k]->nx += cnx * ang[k];
					sl[k]->ny += cny * ang[k];
					sl[k]->nz += cnz * ang[k];
				}
			}

			// Pass 3: write back ONLY split vertices
			i32 welded_verts = 0;
			for (i32 v = 0; v < num_verts; ++v) {
				bake_uv_norm_slot_t *sl =
				    bake_uv_norm_find_or_insert(tbl, mask, pos_buf[v * 4 + 0], pos_buf[v * 4 + 1], pos_buf[v * 4 + 2], tex_buf[v * 2 + 0], tex_buf[v * 2 + 1]);
				if (!sl->has_split) {
					continue;
				}
				f32 nl = sqrtf(sl->nx * sl->nx + sl->ny * sl->ny + sl->nz * sl->nz);
				if (nl > 1e-6f) {
					nor_buf[v * 2 + 0] = bake_f32_to_s16(sl->nx / nl);
					nor_buf[v * 2 + 1] = bake_f32_to_s16(sl->ny / nl);
					pos_buf[v * 4 + 3] = bake_f32_to_s16(sl->nz / nl);
					welded_verts++;
				}
			}
			free(tbl);
			if (welded_verts > 0) {
				mesh_data_build_vertices(md->_->vertex_buffer, md->vertex_arrays);
				updated_cnt++;
			}
		}
	}
	free(done_mds);

	if (updated_cnt > 0) {
		bake_groups_clear_geo_cache();
		bake_release_temp_targets();
		ops_mesh_merge(NULL);
		bake_sync_hp_visibility();
		g_context->ddirty = 3;
		console_info(string("Bake Groups: synced LP normals to UV islands on %d mesh(es).", updated_cnt));
		if (!bake_pending) {
			bake_groups_bake_all();
		}
	}
	else {
		console_info("Bake Groups: LP normals already match UV islands (no internal hard edges found).");
	}

	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

// --- Cached clay mesh preview screenshots with tight AABB centering ---

static any_imap_t    *bake_mesh_preview_map = NULL;
static gpu_texture_t *bake_preview_depth    = NULL;
static bool           bake_preview_warming  = false;

static void bake_groups_clear_previews(void) {
	if (bake_mesh_preview_map != NULL) {
		for (i32 i = 0; i < bake_mesh_preview_map->values->length; ++i) {
			gpu_delete_texture((gpu_texture_t *)bake_mesh_preview_map->values->buffer[i]);
		}
		array_free(bake_mesh_preview_map->keys);
		free(bake_mesh_preview_map->keys);
		array_free(bake_mesh_preview_map->values);
		free(bake_mesh_preview_map->values);
		free(bake_mesh_preview_map);
		bake_mesh_preview_map = NULL;
	}
	bake_preview_warming = false;
}

static gpu_pipeline_t *bake_preview_get_pipe(mesh_data_t *data) {
	static gpu_pipeline_t  *pipes[8] = {0};
	static i32              count    = 0;
	gpu_vertex_structure_t *st       = &data->_->structure;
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
		if (buf[i] < min_x)
			min_x = buf[i];
		if (buf[i] > max_x)
			max_x = buf[i];
		if (buf[i + 1] < min_y)
			min_y = buf[i + 1];
		if (buf[i + 1] > max_y)
			max_y = buf[i + 1];
		if (buf[i + 2] < min_z)
			min_z = buf[i + 2];
		if (buf[i + 2] > max_z)
			max_z = buf[i + 2];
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
		if (wc.x < wmin.x)
			wmin.x = wc.x;
		if (wc.y < wmin.y)
			wmin.y = wc.y;
		if (wc.z < wmin.z)
			wmin.z = wc.z;
		if (wc.x > wmax.x)
			wmax.x = wc.x;
		if (wc.y > wmax.y)
			wmax.y = wc.y;
		if (wc.z > wmax.z)
			wmax.z = wc.z;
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
	mat4_t cam_m = {0.914628634f, 0.404295024f,  0.000007410f, 0.0f, -0.003264803f, 0.007367569f,  0.999967534f, 0.0f,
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
			if (ex > extent)
				extent = ex;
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
		bake_mesh_preview_map = any_imap_create();
	}
	any_imap_set(bake_mesh_preview_map, po->base->uid, tex);
	return tex;
}

gpu_texture_t *bake_groups_get_mesh_preview(mesh_object_t *po) {
	if (po == NULL || bake_mesh_preview_map == NULL) {
		return NULL;
	}
	return any_imap_get(bake_mesh_preview_map, po->base->uid);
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
	bool more         = false;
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
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	gpu_texture_t *old_tex = l->texpaint;
	gpu_texture_t *new_tex = gpu_create_render_target(res_x, res_y, old_tex->format);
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
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		slot_layer_t *l = slot_layer_create((char *)ext, LAYER_SLOT_TYPE_MASK, parent);
		if (l == NULL) {
			if (in_use) {
				draw_begin(saved_cur, false, 0);
			}
			return NULL;
		}
		l->id   = id;
		l->name = string_copy(mode == BAKE_PAINT_SKEW ? "_bake_skew" : "_bake_offset");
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

static void bake_ctrl_undo_clear(bool clear_ring) {
	if (bake_ctrl_undo_rt != NULL) {
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		gpu_execute_and_wait();
		gpu_delete_texture(bake_ctrl_undo_rt);
		bake_ctrl_undo_rt = NULL;
		gpu_cleanup();
		if (in_use) {
			draw_begin(saved_cur, false, 0);
		}
	}
	if (clear_ring) {
		for (i32 i = 0; i < BAKE_CTRL_UNDO_MAX_SLOTS; ++i) {
			free(bake_ctrl_undo_ring[i].r8);
			bake_ctrl_undo_ring[i].r8 = NULL;
			bake_ctrl_undo_ring[i].w  = 0;
			bake_ctrl_undo_ring[i].h  = 0;
		}
	}
}

static void bake_ctrl_undo_ensure_rt(i32 w, i32 h) {
	if (bake_ctrl_undo_rt != NULL && (bake_ctrl_undo_rt->width != w || bake_ctrl_undo_rt->height != h)) {
		gpu_execute_and_wait();
		gpu_delete_texture(bake_ctrl_undo_rt);
		bake_ctrl_undo_rt = NULL;
		gpu_cleanup();
	}
	if (bake_ctrl_undo_rt == NULL) {
		bake_ctrl_undo_rt = gpu_create_render_target(w, h, GPU_TEXTURE_FORMAT_RGBA32);
	}
}

void bake_groups_ctrl_undo_push(slot_layer_t *ctrl, i32 slot) {
	if (ctrl == NULL || ctrl->texpaint == NULL) {
		return;
	}
	i32 uw = ctrl->texpaint->width > BAKE_CTRL_UNDO_MAX_RES ? BAKE_CTRL_UNDO_MAX_RES : ctrl->texpaint->width;
	i32 uh = ctrl->texpaint->height > BAKE_CTRL_UNDO_MAX_RES ? BAKE_CTRL_UNDO_MAX_RES : ctrl->texpaint->height;
	if (_render_path_current_image != NULL) {
		render_path_end();
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bake_ctrl_undo_ensure_rt(uw, uh);
	bake_copy_full(bake_ctrl_undo_rt, ctrl->texpaint);
	gpu_execute_and_wait();
	buffer_t *pix = gpu_get_texture_pixels(bake_ctrl_undo_rt);
	if (pix != NULL && pix->buffer != NULL) {
		bake_ctrl_undo_slot_t *s     = &bake_ctrl_undo_ring[slot & (BAKE_CTRL_UNDO_MAX_SLOTS - 1)];
		size_t                 total = (size_t)uw * (size_t)uh;
		if (s->r8 == NULL || s->w != uw || s->h != uh) {
			free(s->r8);
			s->r8 = malloc(total);
			s->w  = uw;
			s->h  = uh;
		}
		for (size_t i = 0; i < total; ++i) {
			s->r8[i] = pix->buffer[i * 4];
		}
	}
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

void bake_groups_ctrl_undo_swap(slot_layer_t *ctrl, i32 slot) {
	if (ctrl == NULL || ctrl->texpaint == NULL) {
		return;
	}
	bake_ctrl_undo_slot_t *s = &bake_ctrl_undo_ring[slot & (BAKE_CTRL_UNDO_MAX_SLOTS - 1)];
	if (s->r8 == NULL || s->w <= 0 || s->h <= 0) {
		return;
	}
	i32 uw = ctrl->texpaint->width > BAKE_CTRL_UNDO_MAX_RES ? BAKE_CTRL_UNDO_MAX_RES : ctrl->texpaint->width;
	i32 uh = ctrl->texpaint->height > BAKE_CTRL_UNDO_MAX_RES ? BAKE_CTRL_UNDO_MAX_RES : ctrl->texpaint->height;
	if (_render_path_current_image != NULL) {
		render_path_end();
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bake_ctrl_undo_ensure_rt(uw, uh);
	bake_copy_full(bake_ctrl_undo_rt, ctrl->texpaint);
	gpu_execute_and_wait();
	buffer_t *pix       = gpu_get_texture_pixels(bake_ctrl_undo_rt);
	size_t    cur_total = (size_t)uw * (size_t)uh;
	u8       *cur_r8    = malloc(cur_total);
	if (pix != NULL && pix->buffer != NULL) {
		for (size_t i = 0; i < cur_total; ++i) {
			cur_r8[i] = pix->buffer[i * 4];
		}
	}
	else {
		memset(cur_r8, 0, cur_total);
	}

	size_t s_total = (size_t)s->w * (size_t)s->h;
	u8    *rgba    = malloc(s_total * 4);
	for (size_t i = 0; i < s_total; ++i) {
		u8 v            = s->r8[i];
		rgba[i * 4 + 0] = v;
		rgba[i * 4 + 1] = v;
		rgba[i * 4 + 2] = v;
		rgba[i * 4 + 3] = 255;
	}
	buffer_t       wrap    = {.buffer = rgba, .length = s_total * 4, .capacity = s_total * 4};
	gpu_texture_t *tmp_tex = gpu_create_texture_from_bytes_raw(&wrap, s->w, s->h, GPU_TEXTURE_FORMAT_RGBA32);
	bake_copy_full(ctrl->texpaint, tmp_tex);
	if (bake_paint_mode != BAKE_PAINT_NORMAL) {
		bake_copy_full(bake_ctrl_undo_rt, tmp_tex);
	}
	gpu_execute_and_wait();
	gpu_delete_texture(tmp_tex);
	gpu_cleanup();
	free(rgba);

	free(s->r8);
	s->r8 = cur_r8;
	s->w  = uw;
	s->h  = uh;

	if (bake_paint_mode == BAKE_PAINT_NORMAL && bake_ctrl_undo_rt != NULL) {
		gpu_delete_texture(bake_ctrl_undo_rt);
		bake_ctrl_undo_rt = NULL;
		gpu_cleanup();
	}
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

gpu_texture_t *bake_groups_get_ctrl_undo_tex(void) {
	return bake_ctrl_undo_rt;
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

bool bake_groups_paint_redirect_active(void) {
	return bake_paint_mode != BAKE_PAINT_NORMAL && !g_context->material_preview && !g_context->decal_preview && g_context->tool != TOOL_TYPE_BAKE &&
	       g_context->tool != TOOL_TYPE_PICKER && g_context->tool != TOOL_TYPE_MATERIAL && g_context->tool != TOOL_TYPE_CURSOR &&
	       g_context->tool != TOOL_TYPE_COLORID;
}

static i32 bake_count_ready_groups(i32 *first_idx);
static i32 bake_find_group_for_mesh(mesh_object_t *po);

static bool bake_canvas_uses_asset_idx(ui_node_canvas_t *canvas, i32 asset_idx) {
	if (canvas == NULL || canvas->nodes == NULL || asset_idx < 0) {
		return false;
	}
	for (i32 i = 0; i < canvas->nodes->length; ++i) {
		ui_node_t *n = canvas->nodes->buffer[i];
		if (n == NULL || n->type == NULL || !string_equals(n->type, "TEX_IMAGE") || n->buttons == NULL || n->buttons->length == 0) {
			continue;
		}
		ui_node_button_t *but = n->buttons->buffer[0];
		if (but == NULL || but->default_value == NULL || but->default_value->length == 0 || (i32)but->default_value->buffer[0] != asset_idx) {
			continue;
		}
		if (canvas->links != NULL) {
			for (i32 j = 0; j < canvas->links->length; ++j) {
				ui_node_link_t *lnk = canvas->links->buffer[j];
				if (lnk != NULL && lnk->from_id == n->id) {
					return true;
				}
			}
		}
	}
	return false;
}

bool bake_groups_has_live_normal_preview(void) {
	return bake_normal_preview_rt != NULL;
}

bool bake_groups_layer_uses_baked_normal(slot_layer_t *l) {
	if (l == NULL || g_project == NULL || g_project->_ == NULL || g_project->_->assets == NULL || !slot_layer_is_layer(l) || !l->paint_nor ||
	    l->fill_material == NULL || l->fill_material->canvas == NULL) {
		return false;
	}
	asset_t *a = bake_find_map_asset("Baked_Normal");
	if (a == NULL) {
		return false;
	}
	i32 idx = array_index_of(g_project->_->assets, a);
	return bake_canvas_uses_asset_idx(l->fill_material->canvas, idx);
}

static bool bake_any_visible_layer_uses_baked_normal(void) {
	if (g_project == NULL || g_project->_ == NULL || g_project->_->layers == NULL) {
		return false;
	}
	for (i32 i = 0; i < g_project->_->layers->length; ++i) {
		slot_layer_t *l = g_project->_->layers->buffer[i];
		if (l != NULL && slot_layer_is_visible(l) && bake_groups_layer_uses_baked_normal(l)) {
			return true;
		}
	}
	return false;
}

static void bake_refresh_fill_layers_for_mask(u32 updated_mask) {
	if (updated_mask == 0 || g_project == NULL || g_project->_ == NULL || g_project->_->materials == NULL || g_project->_->layers == NULL ||
	    g_project->_->assets == NULL) {
		return;
	}
	slot_material_t  *saved_mat   = g_context->material;
	bake_paint_mode_t saved_pmode = bake_paint_mode;
	bake_paint_mode               = BAKE_PAINT_NORMAL;
	bool refreshed                = false;
	for (i32 mi = 0; mi < g_project->_->materials->length; ++mi) {
		slot_material_t *mat = g_project->_->materials->buffer[mi];
		if (mat == NULL || mat->canvas == NULL) {
			continue;
		}
		bool has_fill = false;
		for (i32 li = 0; li < g_project->_->layers->length; ++li) {
			slot_layer_t *l = g_project->_->layers->buffer[li];
			if (l != NULL && l->fill_material == mat) {
				has_fill = true;
				break;
			}
		}
		if (!has_fill) {
			continue;
		}
		bool uses_baked = false;
		for (i32 m = 0; m < 8; ++m) {
			if ((updated_mask & bake_map_descs[m].flag) == 0) {
				continue;
			}
			asset_t *a = bake_find_map_asset(bake_map_descs[m].name);
			if (a != NULL && bake_canvas_uses_asset_idx(mat->canvas, array_index_of(g_project->_->assets, a))) {
				uses_baked = true;
				break;
			}
		}
		if (uses_baked) {
			g_context->material = mat;
			layers_update_fill_layers_keep_paint();
			refreshed = true;
		}
	}
	bake_paint_mode     = saved_pmode;
	g_context->material = saved_mat;
	if (refreshed) {
		make_material_parse_paint_material(false);
	}
}

bool bake_groups_is_bake_view_active(void) {
	return bake_tab_active;
}

gpu_texture_t *bake_groups_get_normal_preview_tex(void) {
	if (bake_normal_preview_rt != NULL) {
		return bake_normal_preview_rt;
	}
	if (bake_tab_active || (bake_keep_normal_layer && !bake_any_visible_layer_uses_baked_normal())) {
		asset_t *a = bake_find_map_asset("Baked_Normal");
		if (a != NULL && a->image != NULL) {
			return a->image;
		}
	}
	return NULL;
}

bool bake_groups_has_normal_preview(void) {
	return bake_groups_get_normal_preview_tex() != NULL;
}

static void bake_ensure_normal_preview_rt_loaded(void) {
	if (g_project == NULL || g_project->_ == NULL) {
		return;
	}
	i32 pw = config_get_texture_res_x();
	i32 ph = config_get_texture_res_y();
	if (pw > 4096) {
		pw = 4096;
	}
	if (ph > 4096) {
		ph = 4096;
	}
	if (bake_normal_preview_rt != NULL && bake_normal_preview_rt->width == pw && bake_normal_preview_rt->height == ph) {
		return;
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	if (bake_normal_preview_rt != NULL) {
		gpu_execute_and_wait();
		gpu_delete_texture(bake_normal_preview_rt);
		bake_normal_preview_rt = NULL;
		gpu_cleanup();
	}
	bake_normal_preview_rt = gpu_create_render_target(pw, ph, GPU_TEXTURE_FORMAT_RGBA32);
	asset_t *a             = bake_find_map_asset("Baked_Normal");
	if (a != NULL && a->image != NULL) {
		bake_copy_full(bake_normal_preview_rt, a->image);
		gpu_execute_and_wait();
	}
	else if (bake_load_prev_map_into_rt("Baked_Normal", bake_normal_preview_rt)) {
		gpu_execute_and_wait();
	}
	else if ((bake_maps_mask & BAKE_MAP_NORMAL) != 0 && bake_count_ready_groups(NULL) > 0 && !bake_pending) {
		draw_begin(bake_normal_preview_rt, true, 0x00000000);
		draw_end();
		bake_groups_bake_all_ex(true);
	}
	else {
		draw_begin(bake_normal_preview_rt, true, 0x00000000);
		draw_end();
	}
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

static void bake_unload_normal_preview_rt_if_unneeded(void) {
	if (bake_paint_mode != BAKE_PAINT_NORMAL || bake_normal_preview_rt == NULL) {
		return;
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bool is_full_res = (bake_normal_preview_rt->width == config_get_texture_res_x() && bake_normal_preview_rt->height == config_get_texture_res_y());
	if (bake_normal_dirty_for_disk) {
		u64  upgrade_mask          = bake_normal_dirty_mask;
		bool will_upgrade          = (bake_quick_auto_rebake || !is_full_res) && upgrade_mask != 0 && (bake_maps_mask & BAKE_MAP_NORMAL) != 0 && !bake_pending;
		bake_normal_dirty_for_disk = false;
		bake_normal_dirty_mask     = 0;
		if (will_upgrade) {
			if (upgrade_mask == ~0ULL) {
				bake_groups_bake_all_ex(false);
			}
			else {
				bake_groups_bake_mask_ex(upgrade_mask, false);
			}
			bake_pending_only_normal = true;
		}
		else if (is_full_res) {
			bake_save_map_to_disk_and_assets(BAKE_MAP_NORMAL, "Baked_Normal", bake_normal_preview_rt, true);
		}
	}
	gpu_execute_and_wait();
	gpu_delete_texture(bake_normal_preview_rt);
	bake_normal_preview_rt = NULL;
	gpu_cleanup();
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

void bake_groups_set_keep_normal_layer(bool keep) {
	if (bake_keep_normal_layer == keep) {
		return;
	}
	bake_keep_normal_layer   = keep;
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	make_material_parse_mesh_material();
	g_context->ddirty = 2;
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

static void bake_output_dir_picked(char *path) {
	if (path != NULL && path[0] != '\0') {
		strncpy(bake_output_dir, path, sizeof(bake_output_dir) - 1);
		bake_output_dir[sizeof(bake_output_dir) - 1] = '\0';
		ui_dock_redraw(TAB_AREA_SIDEBAR0);
	}
}

void bake_groups_pick_output_dir(void) {
	ui_files_show("", true, false, &bake_output_dir_picked);
}

void bake_groups_clear_output_dir(void) {
	bake_output_dir[0] = '\0';
	ui_dock_redraw(TAB_AREA_SIDEBAR0);
}

void bake_groups_before_project_save(void) {
	if (!bake_normal_dirty_for_disk) {
		return;
	}
	u64 mask                   = bake_normal_dirty_mask != 0 ? bake_normal_dirty_mask : ~0ULL;
	bake_normal_dirty_for_disk = false;
	bake_normal_dirty_mask     = 0;
	if (_render_path_current_image != NULL) {
		render_path_end();
	}
	if ((bake_maps_mask & BAKE_MAP_NORMAL) != 0 && bake_count_ready_groups(NULL) > 0) {
		bool saved_pending       = bake_pending;
		bool saved_quick         = bake_pending_quick;
		bool saved_only_normal   = bake_pending_only_normal;
		bool saved_full          = bake_pending_full;
		u64  saved_grp_mask      = bake_pending_group_mask;
		bake_pending             = true;
		bake_pending_quick       = false;
		bake_pending_only_normal = true;
		bake_pending_full        = (mask == ~0ULL);
		bake_pending_group_mask  = mask;
		bake_groups_exec_next_frame(NULL);
		if (saved_pending && !saved_quick && !saved_only_normal) {
			bake_pending             = true;
			bake_pending_quick       = saved_quick;
			bake_pending_only_normal = saved_only_normal;
			bake_pending_full        = saved_full;
			bake_pending_group_mask  = saved_grp_mask;
		}
		else {
			bake_pending             = false;
			bake_pending_quick       = false;
			bake_pending_only_normal = false;
		}
	}
	else if (bake_normal_preview_rt != NULL && bake_normal_preview_rt->width == config_get_texture_res_x() &&
	         bake_normal_preview_rt->height == config_get_texture_res_y()) {
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		bake_save_map_to_disk_and_assets(BAKE_MAP_NORMAL, "Baked_Normal", bake_normal_preview_rt, true);
		if (in_use) {
			draw_begin(saved_cur, false, 0);
		}
	}
}

void bake_groups_set_paint_mode(bake_paint_mode_t mode) {
	if (bake_paint_mode == mode) {
		return;
	}
	gpu_texture_t *saved_cur = _draw_current;
	bool           in_use    = gpu_in_use;
	if (in_use) {
		draw_end();
	}
	bake_paint_mode = mode;
	if (mode == BAKE_PAINT_SKEW) {
		bake_sync_hp_visibility();
		bake_ensure_normal_preview_rt_loaded();
		bake_ensure_control_layer(BAKE_PAINT_SKEW);
		bake_paint_value = 1.0f;
		bake_show_skew   = true;
		bake_show_cage   = false;
		if (g_context->tool == TOOL_TYPE_BAKE) {
			context_select_tool(TOOL_TYPE_BRUSH);
		}
	}
	else if (mode == BAKE_PAINT_OFFSET) {
		bake_sync_hp_visibility();
		bake_ensure_normal_preview_rt_loaded();
		bake_ensure_control_layer(BAKE_PAINT_OFFSET);
		bake_paint_value = 0.15f;
		bake_show_cage   = true;
		bake_show_skew   = false;
		if (g_context->tool == TOOL_TYPE_BAKE) {
			context_select_tool(TOOL_TYPE_BRUSH);
		}
	}
	else {
		bake_show_skew = false;
		bake_show_cage = false;
		bake_invalidate_tlas();
		bake_release_temp_targets();
		bake_ctrl_undo_clear(false);
		bake_unload_normal_preview_rt_if_unneeded();
		g_context->layers_preview_dirty = true;
	}
	make_material_parse_paint_material(false);
	make_material_parse_mesh_material();
	g_context->ddirty = 2;
	if (ui_view2d_show) {
		ui_view2d_hwnd->redraws = 2;
	}
	if (in_use) {
		draw_begin(saved_cur, false, 0);
	}
}

static void bake_reset_control_layer(slot_layer_t **slot, bake_paint_mode_t target_mode, i32 clear_col) {
	if (*slot != NULL) {
		gpu_texture_t *saved_cur = _draw_current;
		bool           in_use    = gpu_in_use;
		if (in_use) {
			draw_end();
		}
		if (bake_paint_mode != target_mode) {
			slot_layer_unload(*slot);
			free(*slot);
			*slot = NULL;
			gpu_execute_and_wait();
			gpu_cleanup();
		}
		else {
			bake_resize_control_layer_if_needed(*slot, config_get_texture_res_x(), config_get_texture_res_y());
			slot_layer_clear(*slot, clear_col, NULL, 1.0f, 0.0f, 0.0f);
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
		bake_groups_bake_all_ex(bake_paint_mode != BAKE_PAINT_NORMAL && bake_quick_auto_rebake);
	}
}

void bake_groups_reset_skew(void) {
	bake_reset_control_layer(&bake_skew_layer, BAKE_PAINT_SKEW, 0xff000000);
}

void bake_groups_reset_offset(void) {
	bake_reset_control_layer(&bake_offset_layer, BAKE_PAINT_OFFSET, 0xff808080);
}

static bool bake_stroke_dirty              = false;
static bool bake_stroke_was_2d             = false;
static u64  bake_stroke_group_mask         = 0;
static f32  bake_stroke_last_vx            = 0.0f;
static f32  bake_stroke_last_vy            = 0.0f;
static f32  bake_stroke_pick_vx            = 0.0f;
static f32  bake_stroke_pick_vy            = 0.0f;
static u64  bake_undo_slot_group_mask[128] = {0};

static void bake_groups_reset_stroke_tracking(void) {
	bake_stroke_dirty      = false;
	bake_stroke_was_2d     = false;
	bake_stroke_group_mask = 0;
	memset(bake_undo_slot_group_mask, 0, sizeof(bake_undo_slot_group_mask));
}

static bool bake_ray_hits_aabb(const ray_t *ray, f32 bmin_x, f32 bmin_y, f32 bmin_z, f32 bmax_x, f32 bmax_y, f32 bmax_z, f32 max_d, f32 *out_t0) {
	f32 bmin[3] = {bmin_x, bmin_y, bmin_z};
	f32 bmax[3] = {bmax_x, bmax_y, bmax_z};
	f32 org[3]  = {ray->origin.x, ray->origin.y, ray->origin.z};
	f32 dir[3]  = {ray->dir.x, ray->dir.y, ray->dir.z};
	f32 t0 = 0.0f, t1 = max_d;
	for (i32 a = 0; a < 3; ++a) {
		if (fabsf(dir[a]) < 1e-8f) {
			if (org[a] < bmin[a] || org[a] > bmax[a]) {
				return false;
			}
		}
		else {
			f32 inv = 1.0f / dir[a];
			f32 ta  = (bmin[a] - org[a]) * inv;
			f32 tb  = (bmax[a] - org[a]) * inv;
			if (ta > tb) {
				f32 tmp = ta;
				ta      = tb;
				tb      = tmp;
			}
			if (ta > t0)
				t0 = ta;
			if (tb < t1)
				t1 = tb;
			if (t0 > t1) {
				return false;
			}
		}
	}
	if (out_t0 != NULL) {
		*out_t0 = t0;
	}
	return true;
}

static bool bake_get_lp_local_aabb(mesh_object_t *lp, i16 out_min[3], i16 out_max[3]) {
	bake_mesh_geo_t *geo = bake_get_mesh_geo(lp, false, false, 1.0f);
	if (geo == NULL || !geo->has_aabb) {
		return false;
	}
	out_min[0] = geo->aabb_min[0];
	out_min[1] = geo->aabb_min[1];
	out_min[2] = geo->aabb_min[2];
	out_max[0] = geo->aabb_max[0];
	out_max[1] = geo->aabb_max[1];
	out_max[2] = geo->aabb_max[2];
	return true;
}

static i32 bake_pick_lp_group_at(f32 vx, f32 vy) {
	if (bake_groups == NULL || scene_camera == NULL) {
		return -1;
	}
	ray_t *ray = raycast_get_ray(vx, vy, scene_camera);
	if (ray == NULL) {
		return -1;
	}
	i32 best_gi      = -1;
	f32 min_d        = FLT_MAX;
	i32 best_aabb_gi = -1;
	f32 best_aabb_t  = FLT_MAX;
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
			i16 lmin[3], lmax[3];
			if (!bake_get_lp_local_aabb(lp, lmin, lmax)) {
				continue;
			}
			lp->base->transform->scale_world = lp->data->scale_pos;
			transform_build_matrix(lp->base->transform);
			mat4_t m      = lp->base->transform->world_unpack;
			f32    wmin_x = 1e9f, wmin_y = 1e9f, wmin_z = 1e9f;
			f32    wmax_x = -1e9f, wmax_y = -1e9f, wmax_z = -1e9f;
			f32    xs[2] = {lmin[0] / 32767.0f, lmax[0] / 32767.0f};
			f32    ys[2] = {lmin[1] / 32767.0f, lmax[1] / 32767.0f};
			f32    zs[2] = {lmin[2] / 32767.0f, lmax[2] / 32767.0f};
			for (i32 c = 0; c < 8; ++c) {
				f32 x = xs[c & 1], y = ys[(c >> 1) & 1], z = zs[(c >> 2) & 1];
				f32 wx = m.m[0] * x + m.m[4] * y + m.m[8] * z + m.m[12];
				f32 wy = m.m[1] * x + m.m[5] * y + m.m[9] * z + m.m[13];
				f32 wz = m.m[2] * x + m.m[6] * y + m.m[10] * z + m.m[14];
				if (wx < wmin_x)
					wmin_x = wx;
				if (wy < wmin_y)
					wmin_y = wy;
				if (wz < wmin_z)
					wmin_z = wz;
				if (wx > wmax_x)
					wmax_x = wx;
				if (wy > wmax_y)
					wmax_y = wy;
				if (wz > wmax_z)
					wmax_z = wz;
			}
			f32 dx = wmax_x - wmin_x, dy = wmax_y - wmin_y, dz = wmax_z - wmin_z;
			f32 diag  = sqrtf(dx * dx + dy * dy + dz * dz);
			f32 pad   = 0.05f * diag + 0.02f;
			f32 t_exp = FLT_MAX;
			if (bake_ray_hits_aabb(ray, wmin_x - pad, wmin_y - pad, wmin_z - pad, wmax_x + pad, wmax_y + pad, wmax_z + pad, best_aabb_t, &t_exp)) {
				if (t_exp < best_aabb_t) {
					best_aabb_t  = t_exp;
					best_aabb_gi = gi;
				}
			}
			if (!bake_ray_hits_aabb(ray, wmin_x, wmin_y, wmin_z, wmax_x, wmax_y, wmax_z, min_d, NULL)) {
				continue;
			}
			const i16 *va0  = pva->values->buffer;
			const u32 *inda = lp->data->index_array->buffer;
			i32        ilen = lp->data->index_array->length;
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
	return best_gi >= 0 ? best_gi : best_aabb_gi;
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

static u64 bake_dispatch_group_mask_or_fallback(u64 mask) {
	if (mask != 0) {
		for (i32 i = 0; i < bake_groups->length && i < 64; ++i) {
			if ((mask & (1ULL << i)) != 0) {
				bake_group_active = i;
				break;
			}
		}
		bake_groups_bake_mask_ex(mask, bake_quick_auto_rebake);
		return mask;
	}
	if (bake_stroke_was_2d) {
		bake_groups_bake_all_ex(bake_quick_auto_rebake);
		return 0;
	}
	i32 fb_gi = bake_find_group_for_mesh(g_context->paint_object);
	if (fb_gi < 0 && bake_group_active >= 0 && bake_group_active < bake_groups->length) {
		bake_group_t *ag = bake_groups->buffer[bake_group_active];
		if (ag->enabled && ag->lp_uids->length > 0 && ag->hp_uids->length > 0) {
			fb_gi = bake_group_active;
		}
	}
	if (fb_gi >= 0 && fb_gi < 64) {
		mask              = 1ULL << fb_gi;
		bake_group_active = fb_gi;
		bake_groups_bake_mask_ex(mask, bake_quick_auto_rebake);
	}
	return mask;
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
	u64 mask = 0;
	if (ready_count == 1 && only_idx >= 0 && only_idx < 64) {
		mask = 1ULL << only_idx;
	}
	else if (!bake_stroke_was_2d) {
		i32 gi_end = bake_pick_lp_group_at(bake_stroke_last_vx, bake_stroke_last_vy);
		if (gi_end >= 0 && gi_end < 64) {
			bake_stroke_group_mask |= (1ULL << gi_end);
		}
		mask = bake_stroke_group_mask;
	}
	i32 steps                               = g_config->undo_steps > 0 ? g_config->undo_steps : 1;
	i32 slot_i                              = (history_undo_i - 1 + steps) % steps;
	mask                                    = bake_dispatch_group_mask_or_fallback(mask);
	bake_undo_slot_group_mask[slot_i & 127] = mask;
}

void bake_groups_mark_stroke_dirty(bool is_2d) {
	f32 vx = mouse_view_x();
	f32 vy = mouse_view_y();
	if (!bake_stroke_dirty) {
		bake_stroke_dirty      = true;
		bake_stroke_was_2d     = is_2d;
		bake_stroke_group_mask = 0;
		bake_stroke_pick_vx    = vx;
		bake_stroke_pick_vy    = vy;
		if (!is_2d) {
			i32 only_idx = -1;
			if (bake_count_ready_groups(&only_idx) == 1 && only_idx >= 0 && only_idx < 64) {
				bake_stroke_group_mask = 1ULL << only_idx;
			}
			else {
				i32 gi = bake_pick_lp_group_at(vx, vy);
				if (gi >= 0 && gi < 64) {
					bake_stroke_group_mask |= (1ULL << gi);
				}
			}
		}
	}
	else if (is_2d) {
		bake_stroke_was_2d = true;
	}
	else if (bake_count_ready_groups(NULL) > 1) {
		f32 dx = vx - bake_stroke_pick_vx;
		f32 dy = vy - bake_stroke_pick_vy;
		if (dx * dx + dy * dy >= 36.0f) {
			bake_stroke_pick_vx = vx;
			bake_stroke_pick_vy = vy;
			i32 gi              = bake_pick_lp_group_at(vx, vy);
			if (gi >= 0 && gi < 64) {
				bake_stroke_group_mask |= (1ULL << gi);
			}
		}
	}
	bake_stroke_last_vx = vx;
	bake_stroke_last_vy = vy;
}

void bake_groups_update(void) {
	bool tab_active = ui_dock_tab_active(TAB_BAKE);
	if (tab_active != bake_tab_active) {
		bake_tab_active = tab_active;
		bool ready      = g_project != NULL && g_project->_ != NULL && g_project->_->materials != NULL && g_project->_->materials->length > 0 &&
		             g_project->_->layers != NULL && g_project->_->layers->length > 0;
		if (!tab_active) {
			bake_show_overlay = false;
			bake_show_skew    = false;
			bake_show_cage    = false;
			if (bake_paint_mode != BAKE_PAINT_NORMAL) {
				bake_groups_set_paint_mode(BAKE_PAINT_NORMAL);
			}
			else if (ready) {
				make_material_parse_mesh_material();
				g_context->ddirty = 2;
			}
		}
		else if (ready) {
			make_material_parse_mesh_material();
			g_context->ddirty = 2;
		}
	}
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

void bake_groups_on_control_map_changed(i32 undo_slot, i32 object_index) {
	if (!bake_auto_rebake || bake_groups == NULL || bake_groups->length == 0 || bake_pending) {
		return;
	}
	u64 mask = undo_slot >= 0 ? bake_undo_slot_group_mask[undo_slot & 127] : 0;
	if (mask == 0) {
		i32 only_idx = -1;
		if (bake_count_ready_groups(&only_idx) == 1 && only_idx >= 0 && only_idx < 64) {
			mask = 1ULL << only_idx;
		}
		else if (g_project != NULL && g_project->_ != NULL && g_project->_->paint_objects != NULL && object_index >= 0 &&
		         object_index < g_project->_->paint_objects->length) {
			i32 gi = bake_find_group_for_mesh(g_project->_->paint_objects->buffer[object_index]);
			if (gi >= 0 && gi < 64) {
				mask = 1ULL << gi;
			}
		}
	}
	bake_dispatch_group_mask_or_fallback(mask);
}

void bake_groups_draw_3d_previews(void) {
	if ((!bake_show_cage && !bake_show_skew) || bake_groups == NULL || bake_groups->length == 0 || base_player || g_context->capturing_screenshot) {
		return;
	}

	static gpu_pipeline_t *_cage_pipe    = NULL;
	static i32             _cage_w_loc   = 0;
	static i32             _cage_n_loc   = 0;
	static i32             _cage_vp_loc  = 0;
	static i32             _cage_par_loc = 0;
	static i32             _cage_eye_loc = 0;

	static gpu_pipeline_t *_skew_pipe    = NULL;
	static i32             _skew_w_loc   = 0;
	static i32             _skew_n_loc   = 0;
	static i32             _skew_vp_loc  = 0;
	static i32             _skew_par_loc = 0;
	static i32             _skew_eye_loc = 0;
	static i32             _skew_ext_loc = 0;

	if (_cage_pipe == NULL) {
		gpu_vertex_structure_t *vs          = calloc(1, sizeof(gpu_vertex_structure_t));
		*vs                                 = bake_fixed_gbuffer_vs();
		_cage_pipe                          = gpu_create_pipeline();
		_cage_pipe->input_layout            = vs;
		_cage_pipe->vertex_shader           = sys_get_shader("bake_cage_preview.vert");
		_cage_pipe->fragment_shader         = sys_get_shader("bake_cage_preview.frag");
		_cage_pipe->depth_write             = false;
		_cage_pipe->depth_mode              = GPU_COMPARE_MODE_LESS;
		_cage_pipe->cull_mode               = GPU_CULL_MODE_CLOCKWISE;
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
		_skew_pipe                          = gpu_create_pipeline();
		_skew_pipe->input_layout            = vs;
		_skew_pipe->vertex_shader           = sys_get_shader("bake_skew_preview.vert");
		_skew_pipe->fragment_shader         = sys_get_shader("bake_skew_preview.frag");
		_skew_pipe->depth_write             = false;
		_skew_pipe->depth_mode              = GPU_COMPARE_MODE_LESS;
		_skew_pipe->cull_mode               = GPU_CULL_MODE_NONE;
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
		_skew_ext_loc = pipes_get_constant_location("float4");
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
		f32 dist       = math_max(camera_distance(), 0.05f);
		f32 nwidth     = dist * 0.00048f;
		f32 scene_area = 1.0f;
		f32 scene_diag = 2.0f;
		bake_compute_scene_lp_area_and_diag(&scene_area, &scene_diag);
		f32 desired_cell = fmaxf(fmaxf(sqrtf(fmaxf(scene_area, 1e-6f) / 65000.0f), scene_diag * 0.0028f), 0.0005f);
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
				gpu_set_float4(_skew_ext_loc, bake_skew_opacity, 0.0f, 0.0f, 0.0f);
				gpu_set_vertex_buffer(geo->skew_needles_vb);
				gpu_set_index_buffer(geo->skew_needles_ib);
				gpu_draw();
			}
		}
	}

	gpu_set_texture(0, NULL);
	gpu_set_texture(1, NULL);
	gpu_vertex_textures = saved_vt;
}
