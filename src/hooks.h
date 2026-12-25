#pragma once

#include "game.h"

namespace hooks
{
	// Installs every hook whose target resolved and whose feature is enabled.
	bool install();

	// Filename passed to the innermost UObject::LoadPackage running on this thread, or null.
	const wchar_t* loading_package();

	// Trampolines into the unhooked engine functions; null until installed.
	namespace original
	{
		inline game::LoadPackageFn load_package = nullptr;
		inline game::PreloadStartupPackageFn preload_startup_package = nullptr;
		inline game::GetStartupPackageNamesFn get_startup_package_names = nullptr;
		inline game::PassthroughFn load_startup_packages = nullptr;
		inline game::GetModListFn get_mod_list = nullptr;
		inline game::GetModInfoFromFileFn get_mod_info_from_file = nullptr;
		inline game::CreateLoaderFn create_loader = nullptr;
		inline game::PassthroughFn pre_init = nullptr;
		inline game::PassthroughFn finish_initial_load = nullptr;
		inline game::PassthroughFn instance_all_mods = nullptr;
		inline game::BulkSerializeFn bulk_serialize = nullptr;
		inline game::TextureSerializeFn texture_serialize = nullptr;
		inline game::ConfigFindFn config_find = nullptr;
		inline game::ModInfoForClassFn mod_info_for_class = nullptr;
		inline game::MemCrcFn mem_crc = nullptr;
		inline game::LocalizeFn localize = nullptr;
		inline game::ProcessInternalFn process_internal = nullptr;
		inline game::StaticFindObjectFn static_find_object = nullptr;
		inline game::ModArrayAssignFn mod_array_assign = nullptr;
		inline game::NativeFn exec_get_mod_list = nullptr;
		inline game::NativeFn exec_sort = nullptr;
		inline game::LoadMapFn load_map = nullptr;
		inline game::CollectGarbageFn collect_garbage = nullptr;
		inline game::RunnableInitFn render_thread_init = nullptr;
		inline game::ResourceInitFn texture_init_rhi = nullptr;
		inline game::CreateTexture2DFn create_texture2d = nullptr;
		inline game::TickRenderingTickablesFn tick_rendering_tickables = nullptr;
		inline game::ConfigGetIntFn config_get_int = nullptr;
		inline game::CreateResourceFn texture_create_resource = nullptr;
		inline game::ConstructObjectFn construct_object = nullptr;
		inline game::LoadObjectFn load_object = nullptr;
		inline game::CreateImportFn create_import = nullptr;
		inline game::GetAllScriptClassesFn get_all_script_classes = nullptr;
		inline game::FindMaterialMapFn find_material_map = nullptr;
		inline game::SerializeMaterialMapFn serialize_material_map = nullptr;
		inline game::MergeMaterialMapFn merge_material_map = nullptr;
		inline game::AddMergedShaderFn merge_add_shader = nullptr;
		inline game::AddMergedShaderFn merge_add_mesh_shader = nullptr;
		inline game::AddMergedMeshMapFn merge_add_mesh_map = nullptr;
		inline game::CaptureSceneFn capture_scene_cube = nullptr;
		inline game::LoadBulkDataFn load_bulk_data = nullptr;
		inline game::QueueIORequestFn queue_io_request = nullptr;
		inline game::ViewportDeviceFn update_viewport_device = nullptr;
		inline game::AddShaderFn add_shader = nullptr;
		inline game::SerializeShaderRefFn serialize_shader_ref = nullptr;
		inline game::LoadLocalizedFn load_localized = nullptr;
		inline game::ModInfoForObjectFn mod_info_for_object = nullptr;
		inline game::CalcSceneViewFn calc_scene_view = nullptr;
		inline game::RenderBasePassFn render_base_pass = nullptr;
		inline game::RenderGroupEndFn render_group_end = nullptr;
		inline game::LevelReflectsFn level_reflects = nullptr;
		inline game::MarchReflectionsFn march_reflections = nullptr;
		inline game::ResolveSceneColorFn resolve_scene_color = nullptr;
		inline game::RenderOcclusionFn render_occlusion = nullptr;
		inline game::CreateOcclusionProxyFn create_occlusion_proxy = nullptr;
		inline game::RenderSpritesFn render_sprites = nullptr;
		inline game::DrawDistanceScaleFn draw_distance_scale = nullptr;
		inline game::CullObjectFn cull_object = nullptr;
		inline game::SetInstancedMeshFn set_instanced_mesh = nullptr;
		inline game::ConstructFocusProxyFn construct_focus_proxy = nullptr;
		inline game::AddStreamingViewFn add_streaming_view = nullptr;
		inline game::AddMaskRegionFn add_mask_region = nullptr;
		inline game::DrawMaskRegionFn draw_mask_region = nullptr;
		inline game::PerspectiveMatrixFn perspective_matrix = nullptr;
		inline game::FindSetupByGuidFn find_setup_by_guid = nullptr;
		inline game::FindSetupByNameFn find_setup_by_name = nullptr;
		inline game::PollInputFn poll_input = nullptr;
	}
}
