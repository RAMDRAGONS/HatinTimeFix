#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace config
{
	static bool read_bool(const std::wstring& ini, const wchar_t* section, const wchar_t* key, bool fallback)
	{
		wchar_t value[16] {};
		GetPrivateProfileStringW(section, key, fallback ? L"1" : L"0", value, 16, ini.c_str());
		return _wcsicmp(value, L"true") == 0 || wcscmp(value, L"1") == 0;
	}

	static int read_int(const std::wstring& ini, const wchar_t* section, const wchar_t* key, int fallback)
	{
		// GetPrivateProfileInt has no negative values; base 0 also accepts 0x hex.
		wchar_t value[32] {};
		GetPrivateProfileStringW(section, key, L"", value, 32, ini.c_str());
		if (value[0] == L'\0')
		{
			return fallback;
		}
		wchar_t* end = nullptr;
		const long parsed = wcstol(value, &end, 0);
		return end != value ? static_cast<int>(parsed) : fallback;
	}

	static float read_float(const std::wstring& ini, const wchar_t* section, const wchar_t* key, float fallback)
	{
		wchar_t value[32] {};
		GetPrivateProfileStringW(section, key, L"", value, 32, ini.c_str());
		wchar_t* end = nullptr;
		const float parsed = wcstof(value, &end);
		return end != value && std::isfinite(parsed) ? parsed : fallback;
	}

	static std::wstring loaded_ini;
	static FILETIME loaded_time {};

	static FILETIME write_time(const std::wstring& ini)
	{
		WIN32_FILE_ATTRIBUTE_DATA attributes {};
		GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &attributes);
		return attributes.ftLastWriteTime;
	}

	static void load_effects(const std::wstring& ini)
	{
		reflections_in_all_levels = read_bool(ini, L"Reflections", L"AllLevels", true);
		reflections_on_all_materials = read_bool(ini, L"Reflections", L"AllMaterials", false);
		reflections_current_surfaces = read_bool(ini, L"Reflections", L"CurrentSurfaces", true);
		reflections_current_colors = read_bool(ini, L"Reflections", L"CurrentColors", true);
		reflections_skip_unneeded = read_bool(ini, L"Reflections", L"SkipUnneeded", true);
		reflections_skip_empty = read_bool(ini, L"Reflections", L"SkipEmpty", true);
		reflections_vary_steps = read_bool(ini, L"Reflections", L"VarySteps", false);
		reflections_pass_behind = read_bool(ini, L"Reflections", L"PassBehind", true);
		reflections_sharp_contacts = read_bool(ini, L"Reflections", L"SharpContacts", true);
		reflections_smooth = read_bool(ini, L"Reflections", L"Smooth", true);
		reflection_steps = std::clamp(read_int(ini, L"Reflections", L"Steps", 0), 0, 255);
		reflection_rays = std::clamp(read_int(ini, L"Reflections", L"Rays", 0), 0, 2);
		reflection_height = static_cast<float>(std::clamp(read_int(ini, L"Reflections", L"Height", 0), 0, 100000));
		reflection_capture_key = std::clamp(read_int(ini, L"Reflections", L"CaptureKey", 0), 0, 254);
		occlusion_method = std::clamp(read_int(ini, L"AmbientOcclusion", L"Method", 1), 0, 2);
		occlusion_directions = std::clamp(read_int(ini, L"AmbientOcclusion", L"Directions", 0), 0, 9);
		occlusion_steps = std::clamp(read_int(ini, L"AmbientOcclusion", L"Steps", 0), 0, 8);
		occlusion_radius = std::clamp(read_float(ini, L"AmbientOcclusion", L"Radius", 2.0f), 0.1f, 20.0f);
		occlusion_strength = std::clamp(read_float(ini, L"AmbientOcclusion", L"Strength", 1.0f), 0.0f, 10.0f);
		occlusion_thickness = std::clamp(read_float(ini, L"AmbientOcclusion", L"Thickness", 20.0f), 0.0f, 100000.0f);
		occlusion_in_all_levels = read_bool(ini, L"AmbientOcclusion", L"AllLevels", false);
		occlusion_debug = read_bool(ini, L"AmbientOcclusion", L"Debug", false);
		bounce_light = read_bool(ini, L"BounceLight", L"Enabled", false);
		bounce_strength = std::clamp(read_float(ini, L"BounceLight", L"Strength", 1.0f), 0.0f, 10.0f);
		bounce_distance = std::clamp(read_float(ini, L"BounceLight", L"Distance", 150.0f), 1.0f, 10000.0f);
		bounce_directions = std::clamp(read_int(ini, L"BounceLight", L"Directions", 0), 0, 9);
		bounce_steps = std::clamp(read_int(ini, L"BounceLight", L"Steps", 0), 0, 8);
		bounce_debug = read_bool(ini, L"BounceLight", L"Debug", false);
		dof_enabled = read_bool(ini, L"DepthOfField", L"Enabled", true);
		dof_rings = std::clamp(read_int(ini, L"DepthOfField", L"Rings", 0), 0, 6);
		dof_size = std::clamp(read_float(ini, L"DepthOfField", L"Size", 1.0f), 0.0f, 4.0f);
		dof_debug = read_bool(ini, L"DepthOfField", L"Debug", false);
		dof_fix_focus = read_bool(ini, L"DepthOfField", L"FixFocus", true);
		draw_distance = std::clamp(read_float(ini, L"DrawDistance", L"Scale", 1.0f), 0.1f, 100.0f);
	}

	void reload_effects()
	{
		static ULONGLONG checked = 0;
		const ULONGLONG now = GetTickCount64();
		if (now - checked < 1000)
		{
			return;
		}
		checked = now;
		const FILETIME time = write_time(loaded_ini);
		if (CompareFileTime(&time, &loaded_time) != 0)
		{
			loaded_time = time;
			load_effects(loaded_ini);
		}
	}

	void load(const std::wstring& ini)
	{
		loaded_ini = ini;
		loaded_time = write_time(ini);
		load_effects(ini);
		enabled = read_bool(ini, L"General", L"Enabled", enabled);
		profile = read_bool(ini, L"Profile", L"Enabled", profile);
		log_every_package = read_bool(ini, L"Profile", L"LogEveryPackage", log_every_package);
		sample_startup = read_bool(ini, L"Profile", L"SampleStartup", sample_startup);
		sample_map_loads = read_bool(ini, L"Profile", L"SampleMapLoads", sample_map_loads);
		mod_preload_window_mb = read_int(ini, L"Preload", L"ModPreloadWindowMB", mod_preload_window_mb);
		preload_on_demand = read_bool(ini, L"Preload", L"OnDemand", preload_on_demand);
		fast_load_package_lookup = read_bool(ini, L"ModList", L"FastLoadPackageLookup", fast_load_package_lookup);
		skip_disabled_mods = read_bool(ini, L"ModList", L"SkipDisabledMods", skip_disabled_mods);
		prepare_script_copies = read_bool(ini, L"ModList", L"PrepareScriptCopies", prepare_script_copies);
		cache_steam_queries = read_bool(ini, L"ModList", L"CacheSteamQueries", cache_steam_queries);
		skip_missing_localization = read_bool(ini, L"Localization", L"SkipMissingFiles", skip_missing_localization);
		allocator_collect = read_bool(ini, L"Allocator", L"CollectAfterLoads", allocator_collect);
		allocator_lockless = read_bool(ini, L"Allocator", L"Lockless", allocator_lockless);
		suppress_ambiguous_package_dialog = read_bool(ini, L"ModList", L"SuppressAmbiguousPackageDialog", suppress_ambiguous_package_dialog);
		capture_key = read_int(ini, L"Profile", L"CaptureKey", capture_key);
		profile_gpu_passes = read_bool(ini, L"Profile", L"GpuPasses", profile_gpu_passes);
		trace_mod_use = read_bool(ini, L"Profile", L"TraceModUse", trace_mod_use);
		cache_virtual_call_lookups = read_bool(ini, L"Engine", L"CacheVirtualCallLookups", cache_virtual_call_lookups);
		fast_mem_crc = read_bool(ini, L"Engine", L"FastMemCrc", fast_mem_crc);
		fast_script_sort = read_bool(ini, L"Engine", L"FastScriptSort", fast_script_sort);
		large_object_hash = read_bool(ini, L"Engine", L"LargeObjectHash", large_object_hash);
		stream_mod_textures = read_bool(ini, L"Textures", L"StreamModTextures", stream_mod_textures);
		load_mod_sounds_on_demand = read_bool(ini, L"Sounds", L"LoadModSoundsOnDemand", load_mod_sounds_on_demand);
		stream_pool_size_mb = read_int(ini, L"Textures", L"StreamPoolSizeMB", stream_pool_size_mb);
		stream_keep_mips = read_int(ini, L"Textures", L"StreamKeepMips", stream_keep_mips);
		{
			wchar_t value[256] = {};
			GetPrivateProfileStringW(L"Textures", L"StreamTextureGroups", L"0,1,2,3,4,5", value, 256, ini.c_str());
			stream_texture_groups.clear();
			for (const wchar_t* p = value; *p != 0;)
			{
				wchar_t* end = nullptr;
				const long g = wcstol(p, &end, 10);
				if (end == p)
				{
					++p;
					continue;
				}
				stream_texture_groups.push_back(static_cast<int>(g));
				p = end;
			}
		}
		share_identical_textures = read_bool(ini, L"Textures", L"ShareIdenticalTextures", share_identical_textures);
		stream_for_zoom = read_bool(ini, L"Textures", L"StreamForZoom", stream_for_zoom);
		limit_loading_screen_rate = read_bool(ini, L"Engine", L"LimitLoadingScreenRate", limit_loading_screen_rate);
		spread_cube_captures = read_bool(ini, L"Rendering", L"SpreadCubeCaptures", spread_cube_captures);
		clean_hud_masks = read_bool(ini, L"Rendering", L"CleanHudMasks", clean_hud_masks);
		widen_view = read_bool(ini, L"Ultrawide", L"WidenView", widen_view);
		widen_cutscenes = read_bool(ini, L"Ultrawide", L"WidenCutscenes", widen_cutscenes);
		fit_dialogue = read_bool(ini, L"Ultrawide", L"FitDialogue", fit_dialogue);
		fit_hud = read_bool(ini, L"Ultrawide", L"FitHud", fit_hud);
		fit_menus = read_bool(ini, L"Ultrawide", L"FitMenus", fit_menus);
		prompts_from_start = read_bool(ini, L"Input", L"PromptsFromStart", prompts_from_start);
		match_xinput_pads = read_bool(ini, L"Input", L"MatchXInputPads", match_xinput_pads);
		all_switch_prompts = read_bool(ini, L"Input", L"AllSwitchPrompts", all_switch_prompts);
		strip_source_art = read_bool(ini, L"Textures", L"StripSourceArt", strip_source_art);
		census = read_bool(ini, L"Census", L"Enabled", census);
		track_allocations = read_bool(ini, L"Census", L"TrackAllocations", track_allocations);
		track_allocation_sites = read_bool(ini, L"Census", L"TrackAllocationSites", track_allocation_sites);
	}
}
