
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

			f32 prev_global_off = bake_global_ray_offset;
			ui_slider(&bake_global_ray_offset, "Ray Offset", 0.001f, 0.15f, true, 1000.0f, true, UI_ALIGN_RIGHT, true);
			if (bake_global_ray_offset != prev_global_off && (bake_show_cage || bake_show_skew)) {
				g_context->ddirty = 2;
			}
			ui_slider(&bake_global_ray_distance, "Ray Distance", 0.01f, 10.0f, true, 100.0f, true, UI_ALIGN_RIGHT, true);

			if (ui_button("Bake All Groups", UI_ALIGN_CENTER, "")) {
				bake_groups_bake_all();
			}
			if (ui_button("Sync LP Normals to UVs", UI_ALIGN_CENTER, "")) {
				bake_groups_sync_lp_normals_to_uvs();
			}
			if (g_ui->is_hovered) {
				ui_tooltip("Soften hard edges inside UV islands on LP meshes (keeps hard splits at UV seams) and rebake");
			}

			if (bake_output_dir[0] == '\0') {
				if (ui_button("Output: Auto (.arm / Mesh Folder)", UI_ALIGN_CENTER, "")) {
					bake_groups_pick_output_dir();
				}
				if (g_ui->is_hovered) {
					ui_tooltip("Choose custom folder for baked PNG maps (default: next to .arm or mesh file)");
				}
			}
			else {
				ui_row((f32_array_t *)f32_array_create_from_raw_tmp((f32[]){0.82f, 0.18f}, 2));
				char *base = bake_output_dir;
				i32   sep  = string_last_index_of(bake_output_dir, PATH_SEP);
				if (sep >= 0 && bake_output_dir[sep + 1] != '\0') {
					base = bake_output_dir + sep + 1;
				}
				if (ui_button(string_tmp("Out: %s", base), UI_ALIGN_LEFT, "")) {
					bake_groups_pick_output_dir();
				}
				if (g_ui->is_hovered) {
					ui_tooltip(bake_output_dir);
				}
				if (ui_button("X", UI_ALIGN_CENTER, "")) {
					bake_groups_clear_output_dir();
				}
				if (g_ui->is_hovered) {
					ui_tooltip("Reset to automatic output folder");
				}
			}

			bool keep_nor = bake_keep_normal_layer;
			ui_check(&keep_nor, "Keep Normal Preview", "");
			if (keep_nor != bake_keep_normal_layer) {
				bake_groups_set_keep_normal_layer(keep_nor);
			}
			if (g_ui->is_hovered) {
				ui_tooltip("Keep previewing Baked_Normal on the mesh outside the Bake tab (uses BC7 texture, 0 MB extra VRAM)");
			}
		}

		static bool paint_open = true;
		if (ui_panel(&paint_open, "Skew & Offset", false, false, false)) {
			ui_row3();
			i32 mode = (i32)bake_paint_mode;
			ui_radio(&mode, BAKE_PAINT_NORMAL, "Normal Paint", "");
			ui_radio(&mode, BAKE_PAINT_SKEW, "Paint Skew", "");
			ui_radio(&mode, BAKE_PAINT_OFFSET, "Paint Offset", "");
			if (mode != (i32)bake_paint_mode) {
				bake_groups_set_paint_mode((bake_paint_mode_t)mode);
			}

			if (bake_paint_mode != BAKE_PAINT_NORMAL) {
				ui_slider(&bake_paint_value, "Brush Value", 0.0f, 1.0f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
				if (bake_paint_mode == BAKE_PAINT_SKEW) {
					ui_row2();
					if (ui_button("0.0 (Smooth)", UI_ALIGN_CENTER, "")) {
						bake_paint_value = 0.0f;
					}
					if (ui_button("1.0 (Flat)", UI_ALIGN_CENTER, "")) {
						bake_paint_value = 1.0f;
					}
				}
				else {
					ui_row3();
					if (ui_button("0.0 (Tight)", UI_ALIGN_CENTER, "")) {
						bake_paint_value = 0.0f;
					}
					if (ui_button("0.5 (Default)", UI_ALIGN_CENTER, "")) {
						bake_paint_value = 0.5f;
					}
					if (ui_button("1.0 (Expand)", UI_ALIGN_CENTER, "")) {
						bake_paint_value = 1.0f;
					}
				}
			}

			ui_row2();
			if (ui_button("Reset Skew", UI_ALIGN_CENTER, "")) {
				bake_groups_reset_skew();
			}
			if (ui_button("Reset Offset", UI_ALIGN_CENTER, "")) {
				bake_groups_reset_offset();
			}

			ui_check(&bake_auto_rebake, "Auto-Rebake on Stroke End", "");
			if (bake_auto_rebake) {
				ui_check(&bake_quick_auto_rebake, "Quick Auto-Rebake (Normal)", "");
			}

			bool prev_overlay = bake_show_overlay;
			ui_check(&bake_show_overlay, "Show Map Overlay", "");
			if (bake_show_overlay != prev_overlay) {
				make_material_parse_mesh_material();
				g_context->ddirty = 2;
			}

			ui_row2();
			bool prev_cage = bake_show_cage;
			ui_check(&bake_show_cage, "Show Cage", "");
			if (bake_show_cage != prev_cage) {
				g_context->ddirty = 2;
			}
			bool prev_skew = bake_show_skew;
			ui_check(&bake_show_skew, "Show Skew", "");
			if (bake_show_skew != prev_skew) {
				g_context->ddirty = 2;
			}

			if (bake_show_cage) {
				f32 prev_op = bake_cage_opacity;
				ui_slider(&bake_cage_opacity, "Cage Opacity", 0.05f, 0.90f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
				if (bake_cage_opacity != prev_op) {
					g_context->ddirty = 2;
				}
			}

			if (bake_show_skew) {
				f32 prev_sk_len = bake_skew_preview_scale;
				ui_slider(&bake_skew_preview_scale, "Skew Ray Length", 0.05f, 1.50f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
				if (bake_skew_preview_scale != prev_sk_len) {
					g_context->ddirty = 2;
				}
				f32 prev_sk_op = bake_skew_opacity;
				ui_slider(&bake_skew_opacity, "Skew Ray Opacity", 0.05f, 1.00f, true, 100.0f, true, UI_ALIGN_RIGHT, true);
				if (bake_skew_opacity != prev_sk_op) {
					g_context->ddirty = 2;
				}
			}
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
			char *old_name = g->name;
			ui_text_input(&g->name, "", UI_ALIGN_LEFT, true, false);
			if (g->name != old_name) {
				free(old_name);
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
					f32 prev_off = g->ray_offset;
					ui_slider(&g->ray_offset, "Ray Offset", 0.001f, 0.15f, true, 1000.0f, true, UI_ALIGN_RIGHT, true);
					if (g->ray_offset != prev_off && (bake_show_cage || bake_show_skew)) {
						g_context->ddirty = 2;
					}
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
