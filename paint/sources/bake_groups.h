#pragma once

typedef struct bake_group {
	char          *name;
	bool           enabled;
	bool           expanded;
	bool           lp_open;
	bool           hp_open;
	i32_array_t   *lp_uids;
	i32_array_t   *hp_uids;
	f32            ray_offset;
	f32            ray_distance;
	bool           use_custom_ray_params;
	gpu_texture_t *skew_map;   // Stage 3 (lazy init)
	gpu_texture_t *offset_map; // Stage 3 (lazy init)
	bool           dirty;      // Stage 3 (auto-rebake flag)
} bake_group_t;

extern any_array_t    *bake_groups;
extern i32               bake_group_active;
extern u32               bake_maps_mask;
extern f32               bake_global_ray_offset;
extern f32               bake_global_ray_distance;
extern bake_paint_mode_t bake_paint_mode;
extern bool              bake_auto_rebake;
extern bool              bake_show_overlay;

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
