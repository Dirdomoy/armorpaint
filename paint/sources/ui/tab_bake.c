
#include "../global.h"

static void tab_bake_map_check(u32 flag, char *label) {
	bool checked = (bake_maps_mask & flag) != 0;
	ui_check(&checked, label, "");
	if (checked) {
		bake_maps_mask |= flag;
	}
	else {
		bake_maps_mask &= ~flag;
	}
}

static void tab_bake_mesh_hover_preview(mesh_object_t *po) {
	if (!g_ui->is_hovered || !bake_groups_is_valid_mesh(po)) {
		return;
	}
	gpu_texture_t *preview = bake_groups_get_mesh_preview(po);
	if (preview != NULL) {
		ui_tooltip_image(preview, 0);
	}
	ui_tooltip(string_tmp("%s (%d tris)", po->base->name, po->data->index_array->length / 3));
}

static void tab_bake_draw_mesh_list(bake_group_t *g, i32_array_t *uids, bool is_hp) {
	char *title = is_hp ? tr("High Poly") : tr("Low Poly");
	bool *open  = is_hp ? &g->hp_open : &g->lp_open;

	ui_push_id((ui_id_t)(is_hp ? (uintptr_t)g + 2001 : (uintptr_t)g + 2000));
	ui_row((f32_array_t *)f32_array_create_from_raw_tmp((f32[]){0.64f, 0.36f}, 2));
	ui_text(string_tmp("%s (%d)", title, uids->length), UI_ALIGN_LEFT, 0x00000000);
	if (ui_button(*open ? "Done" : (is_hp ? "+ Select HP" : "+ Select LP"), UI_ALIGN_CENTER, "")) {
		*open = !*open;
	}
	ui_pop_id();

	i32 remove_uid = -1;
	for (i32 i = 0; i < uids->length; ++i) {
		i32            uid = uids->buffer[i];
		mesh_object_t *po  = bake_groups_find_mesh(uid);
		if (!bake_groups_is_valid_mesh(po)) {
			continue;
		}
		ui_push_id((ui_id_t)(is_hp ? (uintptr_t)g + 1000 + i : (uintptr_t)g + i));
		ui_row((f32_array_t *)f32_array_create_from_raw_tmp((f32[]){0.82f, 0.18f}, 2));
		ui_text(po->base->name, UI_ALIGN_LEFT, 0x00000000);
		tab_bake_mesh_hover_preview(po);
		if (ui_button("-", UI_ALIGN_CENTER, "")) {
			remove_uid = uid;
		}
		ui_pop_id();
	}
	if (remove_uid >= 0) {
		if (is_hp) {
			bake_group_remove_hp(g, remove_uid);
		}
		else {
			bake_group_remove_lp(g, remove_uid);
		}
	}

	if (*open && g_project != NULL && g_project->_ != NULL && g_project->_->paint_objects != NULL) {
		for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
			mesh_object_t *po = g_project->_->paint_objects->buffer[i];
			if (!bake_groups_is_valid_mesh(po)) {
				continue;
			}
			bool was_in = i32_array_index_of(uids, po->base->uid) >= 0;
			bool in_grp = was_in;
			ui_push_id((ui_id_t)(is_hp ? (uintptr_t)g + 4000 + i : (uintptr_t)g + 3000 + i));
			ui_check(&in_grp, po->base->name, "");
			tab_bake_mesh_hover_preview(po);
			ui_pop_id();
			if (in_grp != was_in) {
				if (in_grp) {
					if (is_hp) {
						bake_group_add_hp(g, po->base->uid);
					}
					else {
						bake_group_add_lp(g, po->base->uid);
					}
				}
				else {
					if (is_hp) {
						bake_group_remove_hp(g, po->base->uid);
					}
					else {
						bake_group_remove_lp(g, po->base->uid);
					}
				}
			}
		}
		ui_separator(2, true);
	}
}

void tab_bake_draw(i32 *htab) {
	if (ui_tab(htab, tr("Bake"), false, -1, false)) {
		bake_groups_init();
		bake_groups_validate();
		bake_groups_warm_mesh_previews();

		ui_begin_sticky();
		ui_row3();
		if (ui_button("+ Add Group", UI_ALIGN_CENTER, "")) {
			bake_groups_add(NULL);
		}
		if (ui_button("Auto-Group", UI_ALIGN_CENTER, "")) {
			bake_groups_auto_group();
		}
		if (ui_button(tr("Clear"), UI_ALIGN_CENTER, "")) {
			bake_groups_clear();
		}
		ui_end_sticky();

		static bool maps_open = true;
		if (ui_panel(&maps_open, tr("Bake Maps"), false, false, false)) {
			ui_row2();
			tab_bake_map_check(BAKE_MAP_NORMAL, tr("Normal"));
			tab_bake_map_check(BAKE_MAP_AO, tr("AO"));
			ui_row2();
			tab_bake_map_check(BAKE_MAP_CURVATURE, tr("Curvature"));
			tab_bake_map_check(BAKE_MAP_HEIGHT, tr("Height"));
			ui_row2();
			tab_bake_map_check(BAKE_MAP_THICKNESS, tr("Thickness"));
			tab_bake_map_check(BAKE_MAP_BENT_NORMAL, tr("Bent Normal"));
			ui_row2();
			tab_bake_map_check(BAKE_MAP_OBJECTID, tr("Object ID"));
			tab_bake_map_check(BAKE_MAP_MATERIALID, tr("Material ID"));

			ui_slider(&bake_global_ray_offset, "Ray Offset", 0.001f, 0.5f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
			ui_slider(&bake_global_ray_distance, "Ray Distance", 0.01f, 10.0f, true, 100.0f, true, UI_ALIGN_RIGHT, true);

			if (ui_button("Bake All Groups", UI_ALIGN_CENTER, "")) {
				bake_groups_bake_all();
			}
		}

		static bool paint_open = true;
		if (ui_panel(&paint_open, "Skew & Offset", false, false, false)) {
			ui_row3();
			i32 mode = (i32)bake_paint_mode;
			ui_radio(&mode, BAKE_PAINT_NORMAL, "Normal Paint", "");
			ui_radio(&mode, BAKE_PAINT_SKEW, "Paint Skew", "");
			ui_radio(&mode, BAKE_PAINT_OFFSET, "Paint Offset", "");
			bake_paint_mode = (bake_paint_mode_t)mode;

			ui_check(&bake_auto_rebake, "Auto-Rebake on Stroke End", "");
			ui_check(&bake_show_overlay, "Show Map Overlay", "");
		}

		ui_separator(4, false);

		if (bake_groups->length == 0) {
			ui_text("No bake groups. Use + Add Group or Auto-Group.", UI_ALIGN_LEFT, 0x00000000);
			return;
		}

		i32 delete_idx = -1;
		for (i32 i = 0; i < bake_groups->length; ++i) {
			bake_group_t *g = bake_groups->buffer[i];
			ui_push_id((ui_id_t)g);

			ui_row((f32_array_t *)f32_array_create_from_raw_tmp((f32[]){0.1f, 0.1f, 0.44f, 0.22f, 0.14f}, 5));
			ui_check(&g->enabled, "", "");
			if (ui_button(g->expanded ? "v" : ">", UI_ALIGN_CENTER, "")) {
				g->expanded = !g->expanded;
			}
			char *name_buf = string_copy(g->name);
			char *new_name = ui_text_input(&name_buf, "", UI_ALIGN_LEFT, true, false);
			if (ui_item_changed() && new_name != NULL && !string_equals(new_name, g->name)) {
				free(g->name);
				g->name = string_copy(new_name);
			}
			if (ui_button(tr("Bake"), UI_ALIGN_CENTER, "")) {
				bake_group_active = i;
				bake_groups_bake_group(i);
			}
			if (ui_button("X", UI_ALIGN_CENTER, "")) {
				delete_idx = i;
			}

			if (g->expanded) {
				tab_bake_draw_mesh_list(g, g->lp_uids, false);
				tab_bake_draw_mesh_list(g, g->hp_uids, true);
				ui_check(&g->use_custom_ray_params, "Custom Ray Params", "");
				if (g->use_custom_ray_params) {
					ui_slider(&g->ray_offset, "Ray Offset", 0.001f, 0.5f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
					ui_slider(&g->ray_distance, "Ray Distance", 0.01f, 10.0f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
				}
				ui_separator(4, true);
			}

			ui_pop_id();
		}

		if (delete_idx >= 0) {
			bake_groups_remove(delete_idx);
		}
	}
}
