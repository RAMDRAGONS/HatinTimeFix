#pragma once

#include <vector>

#include <string>

namespace config
{
	inline bool enabled = true;

	inline bool profile = true;
	inline bool log_every_package = true;

	// < 0: engine behaviour: startup packages preloaded all at once, compressed ones then
	//      re-read and decompressed on the engine's single IO thread.
	//   0: no read-ahead; packages are read and decompressed in parallel as they load.
	// > 0: read-ahead window in MB of package images being built or waiting for their load.
	inline int mod_preload_window_mb = 2048;
	inline bool preload_on_demand = true;

	inline bool fast_load_package_lookup = true;
	inline bool skip_disabled_mods = false;
	inline bool cache_steam_queries = true;
	inline bool prepare_script_copies = true;
	inline bool skip_missing_localization = true;
	inline bool strip_source_art = true;
	inline bool fast_mem_crc = true;
	inline bool cache_virtual_call_lookups = true;
	inline bool fast_script_sort = true;
	inline bool large_object_hash = true;
	inline bool share_identical_textures = true;
	inline bool stream_mod_textures = false;
	inline std::vector<int> stream_texture_groups { 0, 1, 2, 3, 4, 5 };
	inline int stream_keep_mips = 7;
	inline int stream_pool_size_mb = 0;
	inline bool stream_for_zoom = true;
	inline bool load_mod_sounds_on_demand = true;
	inline bool limit_loading_screen_rate = true;
	inline bool spread_cube_captures = true;
	inline bool clean_hud_masks = true;
	inline bool reflections_in_all_levels = true;
	inline bool reflections_on_all_materials = false;
	inline bool reflections_current_surfaces = true;
	inline bool reflections_current_colors = true;
	inline bool reflections_skip_unneeded = true;
	inline bool reflections_skip_empty = true;
	inline bool reflections_vary_steps = false;
	inline bool reflections_pass_behind = true;
	inline bool reflections_sharp_contacts = true;
	inline bool reflections_smooth = true;
	inline int reflection_steps = 0;     // 0: the quality level's own
	inline int reflection_rays = 0;
	inline float reflection_height = 0.0f; // 0: the game's setting
	inline int reflection_capture_key = 0; // virtual key code, 0: none
	inline int occlusion_method = 1;      // 0: the game's own, 1 XeGTAO, 2 GT-VBAO
	inline int occlusion_directions = 0;  // 0: by the game's quality setting
	inline int occlusion_steps = 0;
	inline float occlusion_radius = 2.0f; // times the game's
	inline float occlusion_strength = 1.0f;
	inline float occlusion_thickness = 20.0f;
	inline bool occlusion_in_all_levels = false;
	inline bool occlusion_debug = false;
	inline bool bounce_light = false;
	inline float bounce_strength = 1.0f;
	inline float bounce_distance = 150.0f;
	inline int bounce_directions = 0;     // 0: by the game's quality setting
	inline int bounce_steps = 0;
	inline bool bounce_debug = false;
	inline bool dof_enabled = true;
	inline int dof_rings = 0;      // 0: default
	inline float dof_size = 1.0f;  // times the game's
	inline bool dof_debug = false;
	inline bool dof_fix_focus = true;
	inline float draw_distance = 1.0f; // times the game's setting
	inline bool widen_view = true;
	inline bool widen_cutscenes = true;
	inline bool fit_dialogue = true;
	inline bool fit_hud = true;
	inline bool fit_menus = true;
	inline bool prompts_from_start = true;
	inline bool match_xinput_pads = true;
	inline bool all_switch_prompts = true;
	inline int capture_key = 0x91;
	inline bool trace_mod_use = false;
	inline bool profile_gpu_passes = false;
	inline bool suppress_ambiguous_package_dialog = true;

	inline bool allocator_collect = true;
	inline bool allocator_lockless = true;

	inline bool sample_startup = false;
	inline bool sample_map_loads = false;

	inline bool census = true;
	inline bool track_allocations = false;
	inline bool track_allocation_sites = false;

	void load(const std::wstring& ini);

	// Rereads the settings of the replaced effects when the file changed, at most once a second.
	void reload_effects();
}
