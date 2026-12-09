
#include "global.h"

any_array_t      *bake_groups              = NULL;
i32               bake_group_active        = -1;
u32               bake_maps_mask           = BAKE_MAP_NORMAL | BAKE_MAP_AO;
f32               bake_global_ray_offset   = 0.03f;
f32               bake_global_ray_distance = 1.0f;
bake_paint_mode_t bake_paint_mode          = BAKE_PAINT_NORMAL;
bool              bake_auto_rebake         = true;
bool              bake_show_overlay        = false;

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
	if (g->skew_map != NULL) {
		gpu_delete_texture(g->skew_map);
	}
	if (g->offset_map != NULL) {
		gpu_delete_texture(g->offset_map);
	}
	free(g);
}

static void bake_groups_clear_previews(void);

void bake_groups_clear(void) {
	bake_groups_clear_previews();
	if (bake_groups == NULL) {
		return;
	}
	for (i32 i = 0; i < bake_groups->length; ++i) {
		bake_group_destroy(bake_groups->buffer[i]);
	}
	bake_groups->length = 0;
	bake_group_active   = -1;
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

bool bake_group_add_hp(bake_group_t *g, i32 uid) {
	return g != NULL && bake_group_add_uid(g->hp_uids, uid);
}

void bake_group_remove_hp(bake_group_t *g, i32 uid) {
	if (g != NULL) {
		i32_array_remove(g->hp_uids, uid);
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

	console_info(string("Auto-Group: %d LP, %d HP matched into %d groups", matched_lp, matched_hp, bake_groups->length));
}

static bool bake_pending           = false;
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
	gpu_execute_and_wait();
	gpu_cleanup();
}

static void bake_ensure_targets(i32 w, i32 h) {
	bake_ensure_rt("baketex0", w, h, "RGBA128", GPU_TEXTURE_FORMAT_RGBA128);
	bake_ensure_rt("baketex1", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
	bake_ensure_rt("baketex2", w, h, "RGBA64", GPU_TEXTURE_FORMAT_RGBA64);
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
                          gpu_texture_t *rank, gpu_texture_t *dst, f32 mode, f32 off, f32 dist, f32 gi, f32 ao_str, f32 up_axis, f32 curv_str,
                          f32 id_seed) {
	gpu_raytrace_set_textures(t0, t1, t2, env, sobol, scramble, rank, NULL);
	f32 *f = render_path_raytrace_f32a->buffer;
	f[0]   = mode;
	f[1]   = off;
	f[2]   = dist;
	f[3]   = gi;
	f[4]   = ao_str;
	f[5]   = up_axis;
	f[6]   = curv_str;
	f[7]   = id_seed;
	_gpu_raytrace_dispatch_rays(dst, render_path_raytrace_f32a);
}

static void bake_run_proj_accum(gpu_texture_t *t0, gpu_texture_t *t1, gpu_texture_t *env, gpu_texture_t *sobol, gpu_texture_t *scramble,
                                gpu_texture_t *rank, gpu_texture_t *dst, f32 mode, f32 off, f32 dist, f32 ao_str, f32 up_axis) {
	i32 frames = (dst->width >= 4096 || dst->height >= 4096) ? 4 : 6;
	for (i32 frame = 0; frame < frames; ++frame) {
		bake_run_proj(t0, t1, t1, env, sobol, scramble, rank, dst, mode, off, dist, (f32)frame, ao_str, up_axis, 1.25f, 0.0f);
		gpu_execute_and_wait();
	}
}

static void bake_denoise_group_layer(slot_layer_t *layer, gpu_texture_t *b0, gpu_texture_t *b1, gpu_texture_t *b2, gpu_texture_t *env,
                                     gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank, bool is_normal_map) {
	bake_composite_masked(layer->texpaint, b2);
	i32 passes = (b2->width >= 4096 || b2->height >= 4096) ? 2 : 1;
	for (i32 p = 0; p < passes; ++p) {
		bake_run_proj(b0, b1, layer->texpaint, env, sobol, scramble, rank, b2, 9.0f, 0.0f, 1.0f, 0.0f, 1.0f, is_normal_map ? 1.0f : 0.0f, 1.0f,
		              0.0f);
		gpu_execute_and_wait();
		bake_composite_masked(layer->texpaint, b2);
	}
}

static void bake_exec_group(bake_group_t *g, i32 gi, gpu_texture_t *saved_envmap, gpu_texture_t *sobol, gpu_texture_t *scramble, gpu_texture_t *rank,
                            slot_layer_t *layer_nor, slot_layer_t *layer_ao, slot_layer_t *layer_curv, slot_layer_t *layer_height,
                            slot_layer_t *layer_thick, slot_layer_t *layer_bent, slot_layer_t *layer_objid, slot_layer_t *layer_matid) {
	render_target_t *baketex0 = any_map_get(render_path_render_targets, "baketex0");
	render_target_t *baketex1 = any_map_get(render_path_render_targets, "baketex1");
	render_target_t *baketex2 = any_map_get(render_path_render_targets, "baketex2");

	// 1. Rasterize only this group's LP meshes into FP32 baketex0 (world pos) and baketex1 (world smooth normal)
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

	string_array_t *init_add = any_array_create_from_raw((void *[]){"baketex1"}, 1);
	i32             drawn_lp = 0;
	for (i32 i = 0; i < g->lp_uids->length; ++i) {
		mesh_object_t *lp = bake_groups_find_mesh(g->lp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(lp)) {
			continue;
		}
		gpu_pipeline_t *gpipe = bake_gbuffer_get_pipe(lp->data);
		if (gpipe == NULL) {
			continue;
		}
		lp->base->transform->scale_world = lp->data->scale_pos;
		transform_build_matrix(lp->base->transform);
		mat4_t nmat = mat4_transpose(mat4_inv(lp->base->transform->world));

		render_path_set_target("baketex0", init_add, NULL, GPU_CLEAR_NONE, 0, 0.0f);
		gpu_set_pipeline(gpipe);
		gpu_set_mat4(0, lp->base->transform->world_unpack);
		gpu_set_mat4(64, nmat);
		gpu_set_vertex_buffer(lp->data->_->vertex_buffer);
		gpu_set_index_buffer(lp->data->_->index_buffer);
		gpu_draw();
		render_path_end();
		drawn_lp++;
	}
	array_free(init_add);
	free(init_add);
	if (drawn_lp == 0) {
		return;
	}

	// 2. Build isolated TLAS from this group's HP meshes
	_gpu_raytrace_as_init();
	i32 added_hp = 0;
	for (i32 i = 0; i < g->hp_uids->length; ++i) {
		mesh_object_t *hp = bake_groups_find_mesh(g->hp_uids->buffer[i]);
		if (!bake_groups_is_valid_mesh(hp)) {
			continue;
		}
		hp->base->transform->scale_world = hp->data->scale_pos;
		transform_build_matrix(hp->base->transform);
		_gpu_raytrace_as_add(hp->data->_->vertex_buffer, hp->data->_->index_buffer, hp->base->transform->world_unpack, NULL);
		added_hp++;
	}
	if (added_hp == 0) {
		return;
	}
	_gpu_raytrace_as_build();

	f32 ray_off  = g->use_custom_ray_params ? g->ray_offset : bake_global_ray_offset;
	f32 ray_dist = g->use_custom_ray_params ? g->ray_distance : bake_global_ray_distance;

	if (!bake_load_rt_shader("raytrace_bake_proj")) {
		return;
	}

	// 3A. Maps using baketex0 + baketex1 (Height, IDs, HP-Projected AO/Bent/Thickness)
	if ((bake_maps_mask & BAKE_MAP_HEIGHT) != 0 && layer_height != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 1.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f);
		bake_composite_masked(layer_height->texpaint, baketex2->_image);
	}
	if ((bake_maps_mask & BAKE_MAP_OBJECTID) != 0 && layer_objid != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 2.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f);
		bake_composite_masked(layer_objid->texpaint, baketex2->_image);
	}
	if ((bake_maps_mask & BAKE_MAP_MATERIALID) != 0 && layer_matid != NULL) {
		bake_run_proj(baketex0->_image, baketex1->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 2.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 113.0f);
		bake_composite_masked(layer_matid->texpaint, baketex2->_image);
	}
	if ((bake_maps_mask & BAKE_MAP_AO) != 0 && layer_ao != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 6.0f, ray_off, ray_dist,
		                    g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_ao, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, false);
	}
	if ((bake_maps_mask & BAKE_MAP_BENT_NORMAL) != 0 && layer_bent != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 7.0f, ray_off, ray_dist,
		                    g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_bent, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, true);
	}
	if ((bake_maps_mask & BAKE_MAP_THICKNESS) != 0 && layer_thick != NULL) {
		bake_run_proj_accum(baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 8.0f, ray_off, ray_dist,
		                    g_context->bake_ao_strength, (f32)g_context->bake_up_axis);
		bake_denoise_group_layer(layer_thick, baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, false);
	}

	// 3B. Curvature + Normal last (reuses baketex2 for HP world normals and baketex1 for Curvature / padding ping-pong)
	if ((bake_maps_mask & (BAKE_MAP_NORMAL | BAKE_MAP_CURVATURE)) != 0) {
		bake_run_proj(baketex0->_image, baketex1->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 0.0f, ray_off,
		              ray_dist, (f32)gi, 1.0f, 0.0f, 1.25f, 0.0f);
		gpu_execute_and_wait();

		if ((bake_maps_mask & BAKE_MAP_CURVATURE) != 0 && layer_curv != NULL) {
			bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, baketex1->_image, 3.0f, ray_off,
			              ray_dist, (f32)gi, 1.0f, 0.0f, 1.0f, 0.0f);
			bake_composite_masked(layer_curv->texpaint, baketex1->_image);
		}

		if ((bake_maps_mask & BAKE_MAP_NORMAL) != 0 && layer_nor != NULL) {
			// Pad baketex2 by 2 passes before tangent conversion so UV border texels do not sample (0,0,0)
			bake_run_proj(baketex0->_image, baketex1->_image, baketex2->_image, saved_envmap, sobol, scramble, rank, baketex1->_image, 5.0f, 0.0f,
			              1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f);
			gpu_execute_and_wait();
			bake_run_proj(baketex0->_image, baketex0->_image, baketex1->_image, saved_envmap, sobol, scramble, rank, baketex2->_image, 5.0f, 0.0f,
			              1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f);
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

			g_context->tool      = TOOL_TYPE_BAKE;
			g_context->bake_type = BAKE_TYPE_NORMAL;
			g_context->layer     = layer_nor;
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
		bake_run_proj(b0, b1, tex, env, sobol, scramble, rank, b2, 5.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f);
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

	if (full_bake) {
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

	gpu_execute_and_wait();
	gpu_cleanup();
	bake_ensure_targets(res_x, res_y);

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
	slot_layer_t *layer_nor    = (bake_maps_mask & BAKE_MAP_NORMAL) ? bake_get_or_create_layer("Baked_Normal", BAKE_MAP_NORMAL, !full_bake) : NULL;
	slot_layer_t *layer_ao     = (bake_maps_mask & BAKE_MAP_AO) ? bake_get_or_create_layer("Baked_AO", BAKE_MAP_AO, !full_bake) : NULL;
	slot_layer_t *layer_curv   = (bake_maps_mask & BAKE_MAP_CURVATURE) ? bake_get_or_create_layer("Baked_Curvature", BAKE_MAP_CURVATURE, !full_bake) : NULL;
	slot_layer_t *layer_height = (bake_maps_mask & BAKE_MAP_HEIGHT) ? bake_get_or_create_layer("Baked_Height", BAKE_MAP_HEIGHT, !full_bake) : NULL;
	slot_layer_t *layer_thick  = (bake_maps_mask & BAKE_MAP_THICKNESS) ? bake_get_or_create_layer("Baked_Thickness", BAKE_MAP_THICKNESS, !full_bake) : NULL;
	slot_layer_t *layer_bent   = (bake_maps_mask & BAKE_MAP_BENT_NORMAL) ? bake_get_or_create_layer("Baked_BentNormal", BAKE_MAP_BENT_NORMAL, !full_bake) : NULL;
	slot_layer_t *layer_objid  = (bake_maps_mask & BAKE_MAP_OBJECTID) ? bake_get_or_create_layer("Baked_ObjectID", BAKE_MAP_OBJECTID, !full_bake) : NULL;
	slot_layer_t *layer_matid  = (bake_maps_mask & BAKE_MAP_MATERIALID) ? bake_get_or_create_layer("Baked_MaterialID", BAKE_MAP_MATERIALID, !full_bake) : NULL;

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
		bake_exec_group(g, i, saved_envmap, sobol, scramble, rank, layer_nor, layer_ao, layer_curv, layer_height, layer_thick, layer_bent,
		                layer_objid, layer_matid);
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
	i32              pad_n    = (res_x >= 4096 || res_y >= 4096) ? 12 : 8;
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
			bake_run_proj(baketex0->_image, baketex1->_image, layer_height->texpaint, saved_envmap, sobol, scramble, rank, baketex2->_image, 4.0f, 0.0f,
			              1.0f, 0.0f, 1.0f, 0.0f, 1.25f, 0.0f);
			bake_copy_full(layer_height->texpaint_pack, baketex2->_image);
		}
	}

	_gpu_raytrace_as_init();
	_gpu_raytrace_as_build();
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

void bake_groups_bake_all(void) {
	bake_groups_validate();
	if (bake_groups == NULL || bake_groups->length == 0) {
		console_info("Bake Groups: no groups defined.");
		return;
	}
	if (bake_pending) {
		return;
	}
	bake_pending           = true;
	bake_pending_group_idx = -2;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
}

void bake_groups_bake_group(i32 index) {
	bake_groups_validate();
	if (bake_groups == NULL || index < 0 || index >= bake_groups->length || bake_pending) {
		return;
	}
	bake_pending           = true;
	bake_pending_group_idx = index;
	sys_notify_on_next_frame(&bake_groups_exec_next_frame, NULL);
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
