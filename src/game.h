#pragma once

#include "ue3.h"

#include <windows.h>

#include <cstdint>
#include <string>

// Engine symbols this mod depends on. HatinTimeGame.exe ships without symbols; names are
// the UE3 ones inferred from strings and behaviour, addresses are from the build with
// SHA-256 b27005b5ad5a0929232bfff293c0457b6f8c76f468792e5c6c1f9cb5b7f3bfbf (changelist
// 1999891, compiled Nov 16 2026). Everything is located by signature at runtime.
namespace game
{
	// UObject::LoadPackage(UPackage* Outer, const TCHAR* Filename, DWORD LoadFlags), 0x140122750.
	// Looks up the owning mod through AGameMod::GetLocallyInstalledModList on every call.
	using LoadPackageFn = void* (*)(void* outer, const wchar_t* filename, uint32_t flags);

	// Queues an async read of a whole startup package into a heap buffer that
	// ULinkerLoad::CreateLoader later takes over, 0x1400F00A0. Used by LoadStartupPackages
	// when [Engine.StartupPackages] bSerializeStartupPackagesFromMemory is set.
	using PreloadStartupPackageFn = uint64_t (*)(const wchar_t* package_name);

	// appGetAllStartupPackageNames-style builder, 0x140A79730: the ini StartupPackages plus,
	// for every installed mod, its StartupPackageNames and ScriptPackageName.
	using GetStartupPackageNamesFn = uint64_t (*)(ue3::TArray<ue3::FString>* out, const wchar_t* engine_ini, int32_t creating_hashes);

	// Static AGameMod::GetLocallyInstalledModList(UBOOL LoadPackage), 0x140AFFC90; returns
	// TArray<FGameModInfo> by value through `out`.
	using GetModListFn = ue3::TArray<uint8_t>* (*)(ue3::TArray<uint8_t>* out, uint32_t load_package);

	// AGameMod::GetGameModInfoFromFile(FString FilePath, FString PackageName,
	// FGameModInfo* Info, UBOOL LoadPackage), 0x140AFA330. The FStrings are passed by
	// value, so the callee frees them.
	using GetModInfoFromFileFn = int32_t (*)(ue3::FString* path, ue3::FString* package_name, uint8_t* info, int32_t load_package);

	// ULinkerLoad::CreateLoader(), 0x1400F3AB0: takes over a preloaded buffer if one exists.
	using CreateLoaderFn = uint64_t (*)(uint8_t* linker);

	// Hooks that only time a call. Up to four register arguments are passed through.
	using PassthroughFn = uint64_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);

	using MallocFn = void* (*)(uint32_t size, uint32_t alignment);             // appMalloc, 0x1400B8E20
	using FreeFn = void (*)(void* ptr);                                        // appFree, 0x1400B8CD0
	using ReallocFn = void* (*)(void* ptr, uint32_t size, uint32_t alignment); // appRealloc, 0x1400B90C0
	using ModInfoDtorFn = void (*)(uint8_t* info);                             // ~FGameModInfo, 0x1400ED380
	using ModInfoCopyFn = void (*)(uint8_t* dst, const uint8_t* src);          // FGameModInfo copy constructor, 0x140102B10
	// Localize(Section, Key, Package, LangExt, Optional) into an FString, 0x140109EF0.
	using LocalizeFn = ue3::FString* (*)(ue3::FString* out, const wchar_t* section, const wchar_t* key, const wchar_t* package, const wchar_t* lang, int32_t optional);
	// UObject::LoadLocalized helper reading one package's INT sections, 0x1401219F0; the
	// package name is the second argument.
	using LoadLocalizedFn = void (*)(uintptr_t a, const wchar_t* package, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f);
	using ModArrayAssignFn = void (*)(ue3::TArray<uint8_t>* dst, ue3::TArray<uint8_t>* src);  // TArray<FGameModInfo>::operator=, 0x1401020A0
	using ModArrayDestroyFn = void (*)(ue3::TArray<uint8_t>* array);                         // TArray<FGameModInfo> destructor, 0x1400ECE00
	using ProcessInternalFn = void (*)(void* object, uint8_t* frame, void* result);  // UObject::ProcessInternal, 0x1400E21E0
	using ProcessEventFn = void (*)(void* object, void* function, void* parms, void* result);  // UObject::ProcessEvent, 0x1400E2890
	// StaticFindObject(Class, InOuter (-1 = ANY_PACKAGE), Name, ExactClass), 0x14012D7A0.
	using StaticFindObjectFn = void* (*)(void* klass, intptr_t outer, const wchar_t* name, int32_t exact_class);
	using NativeFn = void (*)(void* object, uint8_t* frame, void* result);  // UnrealScript native (execXXX)
	using LoadMapFn = uint32_t (*)(void* engine, const uint8_t* url, void* pending, ue3::FString* error);
	using CollectGarbageFn = uint64_t (*)(uint64_t keep_flags, int32_t full_purge);
	using RunnableInitFn = uint32_t (*)(void* runnable);
	using ResourceInitFn = void (*)(uint8_t* resource);
	// FD3D9DynamicRHI::CreateTexture2D(Out, SizeX, SizeY, Format, NumMips, Flags, BulkData), 0x140A19F90
	using CreateTexture2DFn = void** (*)(void* rhi, void** out, uint32_t size_x, uint32_t size_y, uint32_t format, uint32_t num_mips, uint32_t flags, void* bulk_data);
	using TickRenderingTickablesFn = void (*)();
	// FConfigCacheIni::GetInt(Section, Key, Value, Filename), 0x140094B80
	using ConfigGetIntFn = uint32_t (*)(void* config, const wchar_t* section, const wchar_t* key, int32_t* value, const void* filename);
	using CreateResourceFn = uint8_t* (*)(uint8_t* texture);
	// StaticConstructObject(Class, Outer, Name, SetFlags, Template, Error, SubobjectRoot, InstanceGraph), 0x14012A410
	using ConstructObjectFn = void* (*)(void* klass, void* outer, uint64_t name, uint64_t flags, void* object_template, void* error, void* subobject_root,
		void* instance_graph);
	// StaticLoadObject(Class, InOuter, Name, Filename, LoadFlags, Sandbox, bAllowObjectReconciliation), 0x140134500
	using LoadObjectFn = void* (*)(void* klass, void* outer, const wchar_t* name, const wchar_t* filename, uint32_t flags, void* sandbox, int32_t reconcile);
	using CreateImportFn = void* (*)(uint8_t* linker, int32_t index); // ULinkerLoad::CreateImport, 0x1400F35A0
	// GetAllScriptClasses(out, BaseClassName): every loaded subclass, cached per name; 0x140AF8190
	using GetAllScriptClassesFn = ue3::TArray<void*>* (*)(ue3::TArray<void*>* out, const ue3::FString* base);
	using LoadShaderCacheFn = uint64_t (*)(void* cache, void* archive, int32_t a3); // FShaderCache serialize/load, 0x140303480
	using FindMaterialMapFn = void* (*)(const void* static_parameters, int32_t platform); // FMaterialShaderMap::FindId, 0x140760350
	using SerializeMaterialMapFn = uint64_t (*)(void* map, void* archive);             // FMaterialShaderMap::Serialize, 0x140766580
	using MergeMaterialMapFn = void* (*)(void* into, void* from);                      // FMaterialShaderMap::Merge, 0x140763EB0
	using AddMergedShaderFn = uint64_t (*)(void* map, void* type, void* shader);         // TShaderMap::AddShader during a merge
	using AddMergedMeshMapFn = uint64_t (*)(void* mesh_map, void* from);                // copies a vertex factory's map during a merge
	using CaptureSceneFn = void (*)(uint8_t* probe, void* view_family); // FSceneCaptureProbeCube::CaptureScene, 0x140624490
	using LoadBulkDataFn = void (*)(uint8_t* bulk, void* dest);
	// FAsyncIOSystemBase::QueueIORequest(FileName, Offset, Size, UncompressedSize, Dest, CompressionFlags, Counter, Priority)
	using QueueIORequestFn = uint64_t (*)(void* io, const void* filename, int32_t offset, int32_t size, int32_t uncompressed_size, void* dest,
		int32_t compression, volatile int32_t* counter, int32_t priority);
	using ViewportDeviceFn = uint64_t (*)(void* viewport);
	using AddShaderFn = uint64_t (*)(void* shader_type, uint8_t* shader);
	using SerializeShaderRefFn = uint8_t* (*)(uint8_t* archive, void** shader);
	using FindFunctionFn = uint8_t* (*)(void* object, uint64_t name, int32_t global); // UObject::FindFunction, 0x14011C820
	using MemCrcFn = uint32_t (*)(const void* data, int32_t length, uint32_t crc); // appMemCrc, 0x140116DF0
	using NameCtorFn = uint64_t* (*)(uint64_t* out, const wchar_t* name, int32_t find_type); // FName(Name, FNAME_Find=0/Add=1), 0x1401197A0
	// AGameMod::GetModInfoForClass(ModClass, Info&), 0x140AF90E0, and
	// GetModInfoForObject(Object) by value, 0x140AF9FC0: each deep-copies the whole mod list
	// to find one mod.
	using ModInfoForClassFn = uint32_t (*)(const void* mod_class, uint8_t* info);
	using ModInfoForObjectFn = uint8_t* (*)(uint8_t* out, const void* object);
	// HatControllerSetup lookups in the loaded Config\Gamepads files: by the pad's DirectInput
	// product GUID, 0x14095D460, and by file name, 0x14095D5B0. The name is passed by value, so
	// the callee frees it.
	using FindSetupByGuidFn = void* (*)(void* setups, const void* guid);
	using FindSetupByNameFn = void* (*)(void* setups, ue3::FString* name);
	// UWindowsClient's input of one viewport, 0x140A5BC30: reads every pad and sends its buttons.
	using PollInputFn = uint64_t (*)(void* viewport, float delta_time);
	// ULocalPlayer::UpdateControllerSetup, 0x1405E8BE0: takes the setup of the connected pad with
	// the player's ControllerId, or keeps the last one when there is none.
	using UpdateControllerSetupFn = uint64_t (*)(void* player);
	// ULocalPlayer::CalcSceneView, 0x1405D3F90, run for every rendered player view, and the
	// FPerspectiveMatrix constructor it calls, 0x1405D1DB0.
	using CalcSceneViewFn = void* (*)(uint8_t* player, void* family, void* location, void* rotation, void* viewport, void* drawer);
	using PerspectiveMatrixFn = void* (*)(void* out, float half_fov_x, float half_fov_y, float mult_x, float mult_y, float min_z, float max_z);
	// FSceneRenderer::RenderDPGBasePass, 0x140825CB0, and RenderDPGEnd, 0x1408268F0: the opaque
	// base pass, and decals, fog and translucency after the lights.
	using RenderBasePassFn = uint64_t (*)(uint8_t* scene_renderer, uint32_t group);
	using LevelReflectsFn = int32_t (*)(void* world_info);
	using ReflectionsEnabledFn = int32_t (*)();
	using MarchReflectionsFn = uint64_t (*)(uint8_t* scene_renderer, uint32_t group, int32_t before_base_pass);
	using ResolveSceneColorFn = uint64_t (*)(uint8_t* scene_targets);
	using RenderGroupEndFn = uint64_t (*)(uint8_t* scene_renderer, uint32_t group, int32_t is_last, int32_t velocities);
	// FAmbientOcclusionSceneProxy::Render, 0x1407BDF10, and the globals that turn it off.
	using RenderOcclusionFn = uint64_t (*)(uint8_t* proxy, void* scene, uint32_t group, uint8_t* view);
	// UAmbientOcclusionEffect::CreateSceneProxy, 0x1407A05A0. Null in levels that turn ambient
	// occlusion off.
	using CreateOcclusionProxyFn = void* (*)(void* effect, const uint8_t* level_settings);
	struct OcclusionSwitches
	{
		const int32_t* mobile = nullptr;  // nonzero while emulating a mobile renderer, 0x141277B54
		const int32_t* effect = nullptr;  // 0x141114A84
		const int32_t* setting = nullptr; // AmbientOcclusion in the system settings, 0x1411149DC
	};
	// RenderBokehDOF, 0x1401A41E0: draws the sprites of Complex depth of field. `focus` is a field
	// of the view.
	using RenderSpritesFn = uint64_t (*)(void* scope, uint8_t* view, const float* focus, float size, int32_t quality, void* texture, int32_t adaptive);
	// FDOFAndBloomPostProcessSceneProxy's constructor, 0x1401B5E60. Run on the game thread.
	using ConstructFocusProxyFn = uint8_t* (*)(uint8_t* proxy, const uint8_t* effect, const uint8_t* level_settings);
	// FSystemSettings::GetMaxDrawDistanceScale, 0x140324740.
	using DrawDistanceScaleFn = float (*)(const void* settings);
	// Checks one object against all views, 0x140823C80. `entry` starts with a pointer to its
	// FPrimitiveSceneInfoCompact.
	using CullObjectFn = uint64_t (*)(uint8_t* culler, uint8_t** entry);
	// FInstancedStaticMeshVertexFactoryShaderParameters::SetMesh, 0x140221670.
	using SetInstancedMeshFn = uint64_t (*)(void* parameters, void* shader, uint8_t* mesh, int32_t element, const uint8_t* view);
	// Queues or draws one FCanvas mask region, 0x14075A0D0. Game thread.
	using AddMaskRegionFn = void (*)(uint8_t* canvas, const float* region);
	// Draws a mask region into the stencil, 0x14075A4C0. Rendering thread.
	using DrawMaskRegionFn = void (*)(uint8_t* region);
	// FStreamingManagerCollection::AddViewInformation, 0x1403E17F0. The sizes are the width of the
	// view in pixels, as it is and as if zoomed in from a field of view of 90 degrees.
	using AddStreamingViewFn = uint64_t (*)(void* manager, const float* origin, float screen_size, float fov_screen_size, float boost,
		int32_t override_location, float duration);
	using FullPathFn = ue3::FString* (*)(ue3::FString* out, const ue3::FString* in); // appConvertRelativePathToFull, 0x1401119E0
	using NameToStringFn = ue3::FString* (*)(const void* name, ue3::FString* out);  // FName::ToString, 0x140135020

	// FUntypedBulkData::Serialize(FArchive& Ar, UObject* Owner, INT Idx, ...), 0x1400E4620.
	// Reads the bulk data inline unless the archive allows lazy loading, in which case it
	// attaches to the linker and loads on first use.
	using BulkSerializeFn = void (*)(uint8_t* bulk, uint8_t* archive, void* owner, uintptr_t a4, uint32_t index, int32_t skip);

	// appUncompressMemory(Flags, UncompressedBuffer, UncompressedSize, CompressedBuffer,
	// CompressedSize), 0x140118C60: zlib (flags & 0xF == 1) or LZO (2). Reentrant once LZO
	// has initialised on its first call.
	using UncompressFn = int32_t (*)(uint32_t flags, void* dst, uint32_t dst_size, const void* src, uint32_t src_size);

	// GPackagePreloads, the TMap<FString, FPreloadEntry> that PreloadStartupPackage fills and
	// ULinkerLoad::CreateLoader consumes: TMap::Set, 0x1400EFDD0, and FindId, 0x140106DF0.
	// `pair` is { const FString* key, const value* }; entries are 44 bytes.
	using PreloadMapAddFn = int32_t* (*)(void* map, int32_t* out_index, const void* const* pair, int32_t* out_existed);
	using PreloadMapFindFn = int32_t* (*)(void* map, int32_t* out_index, const ue3::FString* key);

	using TextureSerializeFn = void (*)(uint8_t* texture, uint8_t* archive);  // UTexture::Serialize, 0x14032FA20
	// FConfigCacheIni::Find(Filename, CreateIfNotFound), 0x1400928F0. Returns the cached file,
	// adding an entry and probing the disk for names it has not seen; callers treat null as
	// "no such file".
	using ConfigFindFn = void* (*)(void* config, const wchar_t* filename, int32_t create);

	struct Symbols
	{
		// Hook targets
		uintptr_t load_package = 0;
		uintptr_t preload_startup_package = 0;
		uintptr_t get_startup_package_names = 0;
		uintptr_t load_startup_packages = 0;     // LoadStartupPackages(), 0x140A7ACE0
		uintptr_t get_mod_list = 0;
		uintptr_t get_mod_info_from_file = 0;
		uintptr_t create_loader = 0;
		uintptr_t pre_init = 0;                  // FEngineLoop::PreInit, 0x140A7BAE0
		uintptr_t finish_initial_load = 0;       // roots every loaded object, 0x140A7B2A0
		uintptr_t instance_all_mods = 0;         // AGameMod::InstanceAllModsStatic, 0x140B0C4F0
		uintptr_t load_map = 0;                  // UGameEngine::LoadMap(URL, Pending, Error), 0x140499170
		uintptr_t collect_garbage = 0;           // UObject::CollectGarbage(KeepFlags, bPerformFullPurge), 0x140137780
		uintptr_t start_rendering_thread = 0;    // StartRenderingThread, 0x1402E26C0
		uintptr_t render_thread_init = 0;        // FRenderingThread::Init, runs on the new thread; 0x1402D85A0
		uintptr_t texture_init_rhi = 0;          // FTexture2DResource::InitRHI, 0x140342060
		uintptr_t create_texture2d = 0;          // FD3D9DynamicRHI::CreateTexture2D, 0x140A19F90
		uintptr_t config_get_int = 0;            // FConfigCacheIni::GetInt, 0x140094B80
		uintptr_t texture_create_resource = 0;   // UTexture2D::CreateResource, 0x14033CC80
		uintptr_t construct_object = 0;          // StaticConstructObject, 0x14012A410
		uintptr_t load_object = 0;               // StaticLoadObject, 0x140134500
		uintptr_t create_import = 0;             // ULinkerLoad::CreateImport, 0x1400F35A0
		uintptr_t get_all_script_classes = 0;    // 0x140AF8190
		uintptr_t load_shader_cache = 0;         // 0x140303480
		uintptr_t find_material_map = 0;         // 0x140760350
		uintptr_t serialize_material_map = 0;    // 0x140766580
		uintptr_t merge_material_map = 0;        // 0x140763EB0
		uintptr_t merge_add_shader = 0;          // 0x140757570, material map's own shaders
		uintptr_t merge_add_mesh_shader = 0;     // 0x140757600, a vertex factory map's shaders
		uintptr_t merge_add_mesh_map = 0;        // 0x140754F70, called at merge +0xF1
		uintptr_t capture_scene_cube = 0;        // FSceneCaptureProbeCube::CaptureScene, 0x140624490
		uintptr_t load_bulk_data = 0;            // FUntypedBulkData::LoadDataIntoMemory, 0x1400E05F0
		uintptr_t queue_io_request = 0;          // FAsyncIOSystemBase::QueueIORequest, 0x1400B4490
		uintptr_t update_viewport_device = 0;    // FD3D9Viewport device (re)creation; inits every render resource the first time; 0x140A26CE0
		uintptr_t add_shader = 0;                // FShaderType::AddToShaderMaps (id map and bytecode set), 0x140305890
		uintptr_t serialize_shader_ref = 0;      // operator<<(FArchive&, FShader*&): type name and id, 0x1402EB460
		uintptr_t tick_rendering_tickables = 0;  // TickRenderingTickables, 0x1402E2E00
		int32_t* render_thread_idle = nullptr;   // set while the rendering thread waits for commands; 0x141277B04
		int32_t* tick_during_load = nullptr;     // rendering thread ticks its tickables while busy; set until a map load ends; 0x14113F50C
		void** dynamic_rhi = nullptr;            // GDynamicRHI, 0x141272098
		int32_t* keep_texture_mip_data = nullptr; // FTexture2DResource::GetData keeps uploaded CPU copies when set; 0x141277B70
		uintptr_t bulk_serialize = 0;
		uintptr_t texture2d_serialize = 0;           // UTexture2D::Serialize, 0x140345F70; locates UTexture::Serialize
		uintptr_t texture_serialize = 0;              // UTexture::Serialize, 0x14032FA20
		uintptr_t config_find = 0;

		MallocFn app_malloc = nullptr;
		FreeFn app_free = nullptr;
		UncompressFn uncompress = nullptr;
		PreloadMapAddFn preload_map_add = nullptr;
		PreloadMapFindFn preload_map_find = nullptr;
		void* preload_map = nullptr;                  // GPackagePreloads, 0x1411632F0
		ReallocFn app_realloc = nullptr;
		ModInfoDtorFn mod_info_dtor = nullptr;
		ModInfoCopyFn mod_info_copy = nullptr;
		FullPathFn to_full_path = nullptr;
		NameToStringFn name_to_string = nullptr;

		void** package_file_cache = nullptr;          // GPackageFileCache, 0x14116B458
		void** gmalloc = nullptr;                     // GMalloc, 0x14113F548
		void** malloc_tbb_vtable = nullptr;           // FMallocTBB, 0x140EE9C00
		void** steam_ugc = nullptr;                   // ISteamUGC* the game caches, 0x1412A54C8
		void** steam_ugc_accessor = nullptr;          // SteamUGC()'s {init, counter, ISteamUGC*}, 0x14112CEA8
		size_t ugc_item_state_slot = 0;               // ISteamUGC::GetItemState's vtable slot in the interface version the game asks for
		ue3::TArray<void*>* objects = nullptr;        // UObject::GObjObjects, 0x14126DDA0
		int32_t* mod_list_state = nullptr;            // 0 none, 1 info, 2 classes loaded; 0x1412AB574
		int32_t* mod_list_forced = nullptr;           // forces the cached copy path; 0x141284C1C
		ue3::TArray<uint8_t>* loaded_game_mods = nullptr; // AGameMod::LoadedGameMods, 0x1412ABF48
		CRITICAL_SECTION* mod_list_lock = nullptr;    // guards LoadedGameMods, 0x141132568
		uintptr_t load_package_mod_list_return = 0;   // after LoadPackage's call to GetLocallyInstalledModList
		uintptr_t mod_info_for_class = 0;
		uintptr_t mod_info_for_object = 0;
		uintptr_t class_lookup_mod_list_return = 0;   // inside the wrapper GetModInfoForClass calls, 0x140B0169B
		uintptr_t object_lookup_mod_list_return = 0;  // inside GetModInfoForObject, 0x140AFA114
		NameCtorFn name_ctor = nullptr;
		uintptr_t mem_crc = 0;
		uintptr_t localize = 0;
		uintptr_t process_internal = 0;
		ProcessEventFn process_event = nullptr;
		uintptr_t static_find_object = 0;
		// Return addresses of execVirtualFunction's three class lookups by name, run on every
		// virtual UnrealScript call (0x1400C0211, 0x1400C0255, 0x1400C02A3).
		uintptr_t virtual_call_lookup_returns[3] = {};
		uintptr_t mod_array_assign = 0;
		uintptr_t ambiguous_package_msgf = 0;        // FPackageFileCache's `call appMsgf` for an ambiguous package name
		ModArrayDestroyFn mod_array_destroy = nullptr;
		uintptr_t exec_get_mod_list_assign_return = 0; // after execGetModList's copy into the script result
		uintptr_t exec_get_mod_list = 0;
		uintptr_t load_localized = 0;
		uintptr_t find_setup_by_guid = 0;
		uintptr_t find_setup_by_name = 0;
		// The DirectInput device enumeration callback, 0x140A4DC70, looks an XInput pad up by GUID,
		// drops the result and then asks for Xbox360.ini by name. Return addresses of both calls.
		uintptr_t xinput_guid_lookup_return = 0;
		uintptr_t xinput_name_lookup_return = 0;
		uintptr_t poll_input = 0;
		UpdateControllerSetupFn update_controller_setup = nullptr;
		const ue3::TArray<uint8_t>* pads = nullptr;       // 0x1412B84E0, see ue3::pad
		uint8_t* const* engine = nullptr;                 // GEngine
		uintptr_t calc_scene_view = 0;
		uintptr_t perspective_matrix = 0;
		uintptr_t render_base_pass = 0;

		// The game's screen-space reflections; not in every build.
		uintptr_t level_reflects = 0; // reads WorldInfo.bAllowSSR
		ReflectionsEnabledFn reflections_enabled = nullptr; // SSRQuality > 0 and the level allows it
		uintptr_t march_reflections = 0;
		uintptr_t resolve_scene_color = 0;
		const uint8_t* scene_targets = nullptr; // GSceneRenderTargets
		float* reflection_height = nullptr;
		size_t view_size = 0; // sizeof(FViewInfo)
		uintptr_t render_group_end = 0;
		uintptr_t render_occlusion = 0;
		uintptr_t create_occlusion_proxy = 0;
		OcclusionSwitches occlusion_switches;
		uintptr_t draw_distance_scale = 0;
		// Return addresses of the calls that limit how far things are drawn or kept moving: objects,
		// lights, shadows, and characters twice. Others pick levels of detail or the step of
		// particle systems, which gets longer the larger the scale is.
		uintptr_t draw_distance_returns[5] = {};
		const void* system_settings = nullptr;        // GSystemSettings, 0x141114990
		uintptr_t cull_object = 0;
		uintptr_t set_instanced_mesh = 0;
		uintptr_t render_sprites = 0;
		uintptr_t add_streaming_view = 0;
		uintptr_t add_mask_region = 0;
		uintptr_t draw_mask_region = 0;
		uintptr_t construct_focus_proxy = 0;
		float* largest_sprite = nullptr;              // DepthOfFieldBokehKernelSizeUpperBound, 0x141114B0C
		void** gsys = nullptr;                        // USystem*, 0x14113F5B0
		const uint32_t* crc_table = nullptr;          // GCRCTable, filled during appInit, 0x14116D830
		uintptr_t exec_sort = 0;                      // UObject::execSort, dynamic array Sort(), 0x1400BE6F0
		NativeFn* natives = nullptr;                  // GNatives, 0x14115A290
		uint8_t** gproperty = nullptr;                // GProperty, 0x14113F5B8
		void** gprop_addr = nullptr;                  // GPropAddr, 0x14113F5E8
		void** gprop_object = nullptr;                // GPropObject, 0x14113F5F0
		FindFunctionFn find_function = nullptr;
		const void* frame_vtable = nullptr;           // FFrame vftable, 0x140BC29C0
	};

	inline Symbols sym;

	// Locates every symbol, logging what is missing. Features check the members they need.
	void resolve();

	// GPackageFileCache->FindPackageFile(Name, NULL, OutFilename, NULL): the path the engine
	// uses as the linker filename and as the preload key.
	bool find_package_file(const wchar_t* package_name, std::wstring& out_path);

	// The same path made absolute the way UObject::LoadPackage does before matching it
	// against mod folders; empty when the package is not found.
	std::wstring find_package_file_full(const wchar_t* package_name);

	// GObjObjects.Num(), or -1 when unresolved.
	int64_t object_count();

	void free_string(ue3::FString& s);

	// UObject::GetName(); empty when FName::ToString is unresolved.
	std::wstring object_name(const void* object);
}
