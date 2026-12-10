#pragma once

#define BAKE_SKEW_LAYER_ID   (-101)
#define BAKE_OFFSET_LAYER_ID (-102)

typedef struct bake_group {
	char        *name;
	bool         enabled;
	bool         expanded;
	bool         lp_open;
	bool         hp_open;
	i32_array_t *lp_uids;
	i32_array_t *hp_uids;
	f32          ray_offset;
	f32          ray_distance;
	bool         use_custom_ray_params;
	bool         dirty; // Stage 3 (auto-rebake flag)
} bake_group_t;

extern any_array_t      *bake_groups;
extern i32               bake_group_active;
extern u32               bake_maps_mask;
extern f32               bake_global_ray_offset;
extern f32               bake_global_ray_distance;
extern bake_paint_mode_t bake_paint_mode;
extern bool              bake_auto_rebake;
extern bool              bake_quick_auto_rebake;
extern bool              bake_show_overlay;
extern bool              bake_show_cage;
extern f32               bake_cage_opacity;
extern bool              bake_show_skew;
extern f32               bake_skew_preview_scale;
extern f32               bake_paint_value;

void           bake_groups_init(void);
void           bake_groups_clear(void);
bake_group_t  *bake_groups_add(const char *name);
void           bake_groups_remove(i32 index);
mesh_object_t *bake_groups_find_mesh(i32 uid);
bool           bake_groups_is_valid_mesh(mesh_object_t *po);
void           bake_groups_validate(void);
bool           bake_group_add_lp(bake_group_t *g, i32 uid);
void           bake_group_remove_lp(bake_group_t *g, i32 uid);
bool           bake_group_add_hp(bake_group_t *g, i32 uid);
void           bake_group_remove_hp(bake_group_t *g, i32 uid);
void           bake_groups_auto_group(void);
void           bake_groups_bake_all(void);
void           bake_groups_bake_group(i32 index);
gpu_texture_t *bake_groups_get_mesh_preview(mesh_object_t *po);
void           bake_groups_warm_mesh_previews(void);

void           bake_groups_set_paint_mode(bake_paint_mode_t mode);
slot_layer_t  *bake_groups_get_control_layer(void);
slot_layer_t  *bake_groups_layer_from_history_id(i32 id);
gpu_texture_t *bake_groups_get_skew_map(void);
gpu_texture_t *bake_groups_get_offset_map(void);
gpu_texture_t *bake_groups_get_active_control_map(void);
void           bake_groups_reset_skew(void);
void           bake_groups_reset_offset(void);
void           bake_groups_mark_stroke_dirty(bool is_2d);
void           bake_groups_update(void);
void           bake_groups_on_control_map_changed(i32 object_index);
void           bake_groups_draw_3d_previews(void);
