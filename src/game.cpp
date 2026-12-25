#include "game.h"

#include "log.h"
#include "sigscan.h"

#include <cstring>
#include <iterator>
#include <vector>

namespace game
{
	namespace
	{
		struct Section
		{
			const uint8_t* data = nullptr;
			size_t size = 0;
		};

		Section text_section()
		{
			Section text;
			sigscan::main_text(text.data, text.size);
			return text;
		}

		uintptr_t find_unique(const Section& text, const char* name, const char* signature)
		{
			sigscan::Pattern pattern;
			if (!sigscan::parse(signature, pattern))
			{
				logx::write("signature %s: malformed", name);
				return 0;
			}
			const std::vector<size_t> hits = sigscan::find_all(text.data, text.size, pattern);
			if (hits.size() != 1)
			{
				logx::write("signature %s: %zu matches, need exactly 1", name, hits.size());
				return 0;
			}
			const uintptr_t address = reinterpret_cast<uintptr_t>(text.data) + hits[0];
			logx::write("  %-28s %p", name, reinterpret_cast<void*>(address));
			return address;
		}

		// RIP-relative operand at `function + offset`, accepted only when the instruction's
		// opcode bytes are `opcode` (so a rebuilt function with moved code is refused).
		uintptr_t rip_operand(uintptr_t function, size_t offset, std::vector<uint8_t> opcode, size_t insn_len, const char* name)
		{
			if (function == 0)
			{
				return 0;
			}
			const uintptr_t insn = function + offset;
			if (!sigscan::bytes_at(insn, opcode))
			{
				logx::write("operand %s: unexpected instruction at +0x%zx", name, offset);
				return 0;
			}
			const uintptr_t target = sigscan::rip_target(insn, opcode.size(), insn_len);
			logx::write("  %-28s %p", name, reinterpret_cast<void*>(target));
			return target;
		}
	}

	void resolve()
	{
		const Section text = text_section();
		if (text.data == nullptr)
		{
			logx::write("no .text section in the main module");
			return;
		}

		logx::write("resolving engine symbols");
		sym.load_package = find_unique(text, "UObject::LoadPackage",
			"40 53 56 57 41 54 41 55 41 56 41 57 48 81 EC 10 01 00 00");
		sym.preload_startup_package = find_unique(text, "PreloadStartupPackage",
			"40 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC D0 00 00 00 48 C7 45 1F ? ? ? ? 48 89 9C 24 10 01 00 00 4C 8B F9 45 33 ED");
		sym.get_startup_package_names = find_unique(text, "GetStartupPackageNames",
			"48 8B C4 55 41 54 41 55 41 56 41 57 48 8D 68 A1 48 81 EC B0 00 00 00 48 C7 45 2F ? ? ? ?");
		sym.load_startup_packages = find_unique(text, "LoadStartupPackages",
			"40 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 81 EC 80 00 00 00 48 C7 45 B0 ? ? ? ? 48 89 9C 24 D0 00 00 00");
		sym.get_mod_list = find_unique(text, "GetLocallyInstalledModList",
			"89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 68 FE FF FF");
		sym.get_mod_info_from_file = find_unique(text, "GetGameModInfoFromFile",
			"48 8B C4 44 89 48 20 48 89 50 10 48 89 48 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 68 98");
		sym.create_loader = find_unique(text, "ULinkerLoad::CreateLoader",
			"40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 68 FF FF FF 48 81 EC 98 01 00 00 48 C7 45 78 ? ? ? ?");
		sym.pre_init = find_unique(text, "FEngineLoop::PreInit",
			"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 58 FC FF FF 48 81 EC 70 04 00 00");
		sym.finish_initial_load = find_unique(text, "FinishInitialLoad",
			"48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 40 48 8B 05 ? ? ? ? 48 85 C0 75 ? 48 8D 0D ? ? ? ? E8 ? ? ? ? 48 89 05 ? ? ? ? E8 ? ? ? ? 48 8B 05 ? ? ? ? 48 89 44 24 20");
		sym.instance_all_mods = find_unique(text, "InstanceAllModsStatic",
			"40 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC B0 00 00 00 48 C7 45 D7 ? ? ? ? 48 89 9C 24 08 01 00 00");
		sym.load_map = find_unique(text, "UGameEngine::LoadMap",
			"48 8B C4 4C 89 48 20 4C 89 40 18 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 A8 FE FF FF 48 81 EC 18 02 00 00 48 C7 85 90 00 00 00 FE FF FF FF");
		sym.collect_garbage = find_unique(text, "UObject::CollectGarbage",
			"48 8B C4 55 57 41 54 41 56 41 57 48 8D 68 B8 48 81 EC 20 01 00 00 48 C7 45 F0 FE FF FF FF 48 89 58 08 48 89 70 10 0F 29 70 C8");
		sym.texture_init_rhi = find_unique(text, "FTexture2DResource::InitRHI",
			"40 55 56 57 41 56 41 57 48 81 EC 90 00 00 00 48 C7 44 24 40 FE FF FF FF 48 89 9C 24 D8 00 00 00 48 8B F9 48 8B 59 60 33 D2 48 8D 4C");
		sym.dynamic_rhi = reinterpret_cast<void**>(rip_operand(sym.texture_init_rhi, 0x12B, { 0x48, 0x8B, 0x0D }, 7, "GDynamicRHI"));
		{
			const uintptr_t get_data = find_unique(text, "FTexture2DResource::GetData",
				"41 55 41 56 48 83 EC 38 83 3D ? ? ? ? 00 4C 8B F1 48 8B 49 60 48 89 5C 24 50 49 8B D8 48 89 6C 24 58");
			sym.keep_texture_mip_data = reinterpret_cast<int32_t*>(rip_operand(get_data, 0x165, { 0x83, 0x3D }, 7, "keep texture mip data flag"));
		}
		sym.create_texture2d = find_unique(text, "FD3D9DynamicRHI::CreateTexture2D",
			"48 8B C4 44 89 48 20 44 89 40 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 48 C7 40 C0 FE FF FF FF 48 89 58 08 48 8B F2 48 8B D9");
		sym.config_get_int = find_unique(text, "FConfigCacheIni::GetInt",
			"40 56 48 83 EC 50 48 C7 44 24 30 FE FF FF FF 48 89 5C 24 60 49 8B F1 33 DB 48 89 5C 24 38 48 89 5C 24 40 48 8B 84 24 80 00 00 00 48 89 44 24 20 4C 8D 4C 24 38 E8 ? ? ? ? 85 C0 74 1E");
		sym.texture_create_resource = find_unique(text, "UTexture2D::CreateResource",
			"48 8B C4 55 41 54 41 55 41 56 41 57 48 8B EC 48 81 EC 80 00 00 00 48 C7 45 B0 FE FF FF FF 48 89 58 10 48 89 70 18 48 89 78 20 48 8B F9 45 33 ED");
		sym.construct_object = find_unique(text, "StaticConstructObject",
			"4C 89 44 24 18 55 56 57 41 54 41 56 48 81 EC 80 00 00 00 48 C7 44 24 50");
		sym.load_object = find_unique(text, "StaticLoadObject",
			"48 8B C4 4C 89 48 20 4C 89 40 18 48 89 50 10 48 89 48 08 53 56 57 48 81");
		sym.create_import = find_unique(text, "ULinkerLoad::CreateImport",
			"48 8B C4 55 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 60 48 C7 45 D0 FE");
		sym.get_all_script_classes = find_unique(text, "GetAllScriptClasses",
			"48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 60 48 C7 45 C8 FE FF FF FF 48 89 9C 24 B8 00 00 00 48");
		sym.load_shader_cache = find_unique(text, "FShaderCache load",
			"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 78 FE FF FF 48 81 EC 50 02 00 00 48 C7 45 38");
		sym.find_material_map = find_unique(text, "FMaterialShaderMap::FindId", "48 83 EC 28 48 63 C2 4C 8B C1 48 8D 14 C0 48 8D");
		sym.serialize_material_map = find_unique(text, "FMaterialShaderMap::Serialize", "40 55 48 83 EC 20 48 89 5C 24 38 48 8B E9 48 8B");
		sym.merge_material_map = find_unique(text, "FMaterialShaderMap::Merge", "40 56 57 48 83 EC 28 48 89 5C 24 40 33 F6 4C 89");
		{
			// TShaderMap<FMeshMaterialShaderType>::AddShader and the FMaterialShaderType one are
			// identical apart from their call targets and are laid out back to back, material first.
			sigscan::Pattern pattern;
			sigscan::parse("40 57 48 83 EC 40 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 60 48 89 74 24 68 49 8B F8 48 8B DA 48 8B F1 4C 89 44 24 58 "
						   "4D 85 C0 74 09 49 8B C8 E8 ? ? ? ? 90 48 89 5C 24 28 48 8D 44 24 58 48 89 44 24 30 45 33 C9 4C 8D 44 24 28 48 8D 54 24 50 "
						   "48 8B CE E8 ? ? ? ? 90 48 8B 4C 24 58 48 85 C9 74 06 E8 ? ? ? ? 90 33 DB 39 5E 48 7E 0F 48 8B CF E8 ? ? ? ? FF C3 3B 5E 48 "
						   "7C F1 48 8B 5C 24 60 48 8B 74 24 68 48 83 C4 40 5F C3",
				pattern);
			const std::vector<size_t> hits = sigscan::find_all(text.data, text.size, pattern);
			if (hits.size() == 2 && hits[1] - hits[0] == 0x90)
			{
				sym.merge_add_shader = reinterpret_cast<uintptr_t>(text.data) + hits[0];
				sym.merge_add_mesh_shader = reinterpret_cast<uintptr_t>(text.data) + hits[1];
				logx::write("  %-28s %p", "TShaderMap add (material)", reinterpret_cast<void*>(sym.merge_add_shader));
				logx::write("  %-28s %p", "TShaderMap add (vertex factory)", reinterpret_cast<void*>(sym.merge_add_mesh_shader));
			}
			else
			{
				logx::write("signature TShaderMap add: %zu matches, need an adjacent pair", hits.size());
			}
		}
		if (sym.merge_material_map != 0 && *reinterpret_cast<const uint8_t*>(sym.merge_material_map + 0xF1) == 0xE8)
		{
			sym.merge_add_mesh_map = sigscan::rip_target(sym.merge_material_map + 0xF1, 1, 5);
		}
		sym.capture_scene_cube = find_unique(text, "FSceneCaptureProbeCube::CaptureScene",
			"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 E8 FD FF FF 48 81 EC 50 03 00 00 48 C7 45 30");
		sym.load_bulk_data = find_unique(text, "FUntypedBulkData::LoadDataIntoMemory",
			"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B FA 48 8B 49 34 48 8B 01 FF 50 50");
		sym.queue_io_request = find_unique(text, "FAsyncIOSystemBase::QueueIORequest",
			"48 8B C4 55 41 54 41 55 41 56 41 57 48 8D 68 C9 48 81 EC 90 00 00 00 48 C7 45 9F FE FF FF FF");
		sym.update_viewport_device = find_unique(text, "D3D9 viewport device update",
			"48 8B C4 55 41 54 41 55 41 56 41 57 48 8D A8 ? F8 FF FF 48 81 EC ? ? 00 00 48 C7 45 50 FE FF FF FF 48 89 58 10 48 89 70 18");
		sym.add_shader = find_unique(text, "FShaderType::AddToShaderMaps",
			"48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8D 42 5C 48 89 54 24 28 48 8B FA 48 89 44 24 20 48 8D B1 88 00 00 00");
		sym.serialize_shader_ref = find_unique(text, "operator<<(FArchive&, FShader*&)",
			"48 89 5C 24 20 55 57 41 56 48 8B EC 48 83 EC 30 83 79 18 00 4C 8B F2 48 8B D9 0F 84 8A 00 00 00");
		sym.tick_rendering_tickables = find_unique(text, "TickRenderingTickables",
			"48 83 EC 58 8B 05 ? ? ? ? 0F 29 74 24 30 0F 29 7C 24 20 F2 0F 10 3D ? ? ? ? A8 01 75 32");
		sym.render_thread_idle = reinterpret_cast<int32_t*>(rip_operand(sym.tick_rendering_tickables, 0x5D, { 0x83, 0x3D }, 7, "rendering thread idle flag"));
		sym.tick_during_load = reinterpret_cast<int32_t*>(rip_operand(sym.load_map, 0x223, { 0x89, 0x3D }, 6, "tick rendering thread during load flag"));
		sym.start_rendering_thread = find_unique(text, "StartRenderingThread",
			"40 53 48 83 EC 60 48 C7 44 24 40 FE FF FF FF C7 05 ? ? ? ? 01 00 00 00 BA 08 00 00 00 8D 4A 04 E8");
		{
			// new FRenderingThread: its vftable is loaded at +0x32; slot 0 is Init.
			const auto* vtable = reinterpret_cast<const uintptr_t*>(rip_operand(sym.start_rendering_thread, 0x32, { 0x48, 0x8D, 0x0D }, 7, "FRenderingThread vftable"));
			sym.render_thread_init = vtable != nullptr ? vtable[0] : 0;
		}

		sym.bulk_serialize = find_unique(text, "FUntypedBulkData::Serialize",
			"40 53 56 57 41 57 48 83 EC 28 83 7A 1C 00 4D 8B F8 48 8B FA 48 8B F1 0F 84 ? ? ? ? 48 8D 51 08 41 B8 04 00 00 00 48 8B CF E8");

		sym.texture2d_serialize = find_unique(text, "UTexture2D::Serialize",
			"40 53 57 41 56 48 83 EC 40 48 89 74 24 70 48 8B D9 48 8B F2 E8 ? ? ? ? 4C 8B C3 48 8D 8B 38 01 00 00 48 8B D6 E8");
		// FConfigCacheIni::GetString starts by calling Find.
		const uintptr_t config_get_string = find_unique(text, "FConfigCacheIni::GetString",
			"41 54 41 56 41 57 48 83 EC 40 48 C7 44 24 28 FE FF FF FF 48 89 5C 24 60 48 89 6C 24 68 48 89 74 24 70 48 89 7C 24 78");
		sym.config_find = rip_operand(config_get_string, 0x3B, { 0xE8 }, 5, "FConfigCacheIni::Find");
		sym.uncompress = reinterpret_cast<UncompressFn>(find_unique(text, "appUncompressMemory",
			"40 53 48 83 EC 20 83 E1 0F 4D 8B D1 45 8B D8 48 8B DA 83 E9 01 74 3A 83 F9 01 74 1D 48 8B 0D ? ? ? ? 48 8D 15 ? ? ? ? E8"));

		sym.app_free = reinterpret_cast<FreeFn>(find_unique(text, "appFree",
			"40 53 48 83 EC 20 48 8B D9 48 8B 0D ? ? ? ? 48 85 C9 75 ? E8 ? ? ? ? 48 8B 0D ? ? ? ? 48 8B 01 48 8B D3 48 83 C4 20 5B 48 FF 60 20"));
		sym.app_realloc = reinterpret_cast<ReallocFn>(find_unique(text, "appRealloc",
			"48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 41 8B D8 48 8B 0D ? ? ? ? 8B FA"));
		sym.mod_info_dtor = reinterpret_cast<ModInfoDtorFn>(find_unique(text, "~FGameModInfo",
			"40 57 48 83 EC 30 48 C7 44 24 20 ? ? ? ? 48 89 5C 24 40 48 8B D9 33 FF 48 89 B9 CC 01 00 00"));
		sym.to_full_path = reinterpret_cast<FullPathFn>(find_unique(text, "appConvertRelativePathToFull",
			"48 89 54 24 10 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 70"));
		sym.name_to_string = reinterpret_cast<NameToStringFn>(find_unique(text, "FName::ToString",
			"48 89 54 24 10 53 48 83 EC 30 48 C7 44 24 28 FE FF FF FF 48 8B DA 33 C0 89 44 24 20 48 89 02 48 89 42 08 C7 44 24 20 01 00 00 00 E8 ? ? ? ? 48 8B C3 48 83 C4 30 5B C3"));

		// UTexture2D::Serialize starts by calling UTexture::Serialize.
		sym.texture_serialize = rip_operand(sym.texture2d_serialize, 0x14, { 0xE8 }, 5, "UTexture::Serialize");

		// PreloadStartupPackage: call TMap::Set, then call appMalloc for the read counter
		sym.preload_map_add = reinterpret_cast<PreloadMapAddFn>(
			rip_operand(sym.preload_startup_package, 0x4F6, { 0xE8 }, 5, "GPackagePreloads Set"));
		sym.app_malloc = reinterpret_cast<MallocFn>(rip_operand(sym.preload_startup_package, 0x537, { 0xE8 }, 5, "appMalloc"));
		// CreateLoader: lea rcx, GPackagePreloads; call FindId
		sym.preload_map = reinterpret_cast<void*>(rip_operand(sym.create_loader, 0x221, { 0x48, 0x8D, 0x0D }, 7, "GPackagePreloads"));
		sym.preload_map_find = reinterpret_cast<PreloadMapFindFn>(
			rip_operand(sym.create_loader, 0x228, { 0xE8 }, 5, "GPackagePreloads FindId"));

		// mov rcx, cs:GPackageFileCache
		sym.package_file_cache = reinterpret_cast<void**>(
			rip_operand(sym.preload_startup_package, 0x36, { 0x48, 0x8B, 0x0D }, 7, "GPackageFileCache"));
		// mov rcx, cs:GMalloc
		sym.gmalloc = reinterpret_cast<void**>(
			rip_operand(reinterpret_cast<uintptr_t>(sym.app_free), 0x9, { 0x48, 0x8B, 0x0D }, 7, "GMalloc"));
		// appFree: call the lazy GMalloc constructor, which does lea rax, FMallocTBB vftable
		sym.malloc_tbb_vtable = reinterpret_cast<void**>(rip_operand(
			rip_operand(reinterpret_cast<uintptr_t>(sym.app_free), 0x15, { 0xE8 }, 5, "GMalloc constructor"), 0x1C, { 0x48, 0x8D, 0x05 }, 7, "FMallocTBB vftable"));
		// All in GetGameModInfoFromFile, whose code around them shifts between builds.
		{
			// mov r15, cs:<cached ISteamUGC>
			const uintptr_t cached = find_unique(text, "ISteamUGC cache use", "C7 45 88 01 00 00 00 4C 8B 3D ? ? ? ? EB ? C7 45 88 00 00 00 00 4C 8B 3D");
			sym.steam_ugc = reinterpret_cast<void**>(rip_operand(cached, 0x7, { 0x4C, 0x8B, 0x3D }, 7, "ISteamUGC cache"));
			// Before the online subsystem exists the function asks SteamUGC() directly.
			const uintptr_t direct = find_unique(text, "SteamUGC call",
				"48 8D 0D ? ? ? ? FF 15 ? ? ? ? 4C 8B 38 48 8D 0D ? ? ? ? FF 15 ? ? ? ? 4D 85 FF 74 ? 48 83 38 00 75 ? E8");
			sym.steam_ugc_accessor = reinterpret_cast<void**>(rip_operand(direct, 0x0, { 0x48, 0x8D, 0x0D }, 7, "SteamUGC accessor"));
			// The slots move between Steamworks interface versions, so they are taken from the
			// game's own calls: GetItemState through rax, then GetItemInstallInfo through r10.
			const uintptr_t item = find_unique(text, "ISteamUGC::GetItemState call", "FF 90 ? ? 00 00 A8 04 0F 86 ? ? ? ? BA 08 00 00 00 B9 00 02 00 00 E8");
			if (item != 0 && sigscan::bytes_at(item + 0x48, { 0x41, 0xFF, 0x92 }))
			{
				const int32_t item_state = *reinterpret_cast<const int32_t*>(item + 0x2);
				const int32_t install_info = *reinterpret_cast<const int32_t*>(item + 0x4B);
				if (item_state > 0 && item_state % 8 == 0 && install_info == item_state + 8)
				{
					sym.ugc_item_state_slot = static_cast<size_t>(item_state) / 8;
				}
			}
		}
		if (sym.ugc_item_state_slot == 0)
		{
			logx::write("ISteamUGC calls not found in GetGameModInfoFromFile");
		}
		// mov rdx, cs:GObjObjects.Data
		sym.objects = reinterpret_cast<ue3::TArray<void*>*>(
			rip_operand(sym.load_startup_packages, 0x27F, { 0x48, 0x8B, 0x15 }, 7, "GObjObjects"));
		// cmp cs:forced, esi
		sym.mod_list_forced = reinterpret_cast<int32_t*>(
			rip_operand(sym.get_mod_list, 0x39, { 0x39, 0x35 }, 6, "mod list forced-cache flag"));
		// mov ecx, cs:state
		sym.mod_list_state = reinterpret_cast<int32_t*>(
			rip_operand(sym.get_mod_list, 0x49, { 0x8B, 0x0D }, 6, "mod list cache state"));
		// lea rcx, lock
		sym.mod_list_lock = reinterpret_cast<CRITICAL_SECTION*>(
			rip_operand(sym.get_mod_list, 0x107, { 0x48, 0x8D, 0x0D }, 7, "mod list lock"));
		// add rdx, cs:LoadedGameMods.Data
		sym.loaded_game_mods = reinterpret_cast<ue3::TArray<uint8_t>*>(
			rip_operand(sym.get_mod_list, 0x17F, { 0x48, 0x03, 0x15 }, 7, "AGameMod::LoadedGameMods"));
		// call FGameModInfo::FGameModInfo(const FGameModInfo&)
		sym.mod_info_copy = reinterpret_cast<ModInfoCopyFn>(
			rip_operand(sym.get_mod_list, 0x186, { 0xE8 }, 5, "FGameModInfo copy"));

		sym.process_internal = find_unique(text, "UObject::ProcessInternal",
			"40 53 55 56 57 41 56 48 81 EC 90 00 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 84 24 80 00 00 00");
		sym.process_event = reinterpret_cast<ProcessEventFn>(find_unique(text, "UObject::ProcessEvent",
			"40 55 41 54 41 55 41 56 41 57 48 81 EC C0 00 00 00 48 8D 6C 24 30 48 C7 85 80 00 00 00 FE FF FF FF"));
		sym.static_find_object = find_unique(text, "StaticFindObject",
			"40 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70 48 C7 44 24 40 FE FF FF FF 48 89 9C 24 B0 00 00");
		{
			const uintptr_t exec_virtual = find_unique(text, "UObject::execVirtualFunction",
				"4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 53 55 56 57 41 54 41 56 48 83 EC 48 48 8B 42 24 48 8B E9 4C 8B F2 48 8B 18 48 83 C0 08 48 89 42 24 48 8B 0D");
			const size_t calls[3] = { 0x6C, 0xB0, 0xFE };
			bool ok = exec_virtual != 0 && sym.static_find_object != 0;
			for (size_t i = 0; ok && i < 3; ++i)
			{
				ok = sigscan::bytes_at(exec_virtual + calls[i], { 0xE8 }) && sigscan::rip_target(exec_virtual + calls[i], 1, 5) == sym.static_find_object;
			}
			for (size_t i = 0; ok && i < 3; ++i)
			{
				sym.virtual_call_lookup_returns[i] = exec_virtual + calls[i] + 5;
			}
			if (!ok && exec_virtual != 0)
			{
				logx::write("execVirtualFunction's class lookups are not where expected; not cached");
			}
		}
		sym.localize = find_unique(text, "Localize",
			"4C 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 F1 48 81 EC");
		sym.load_localized = find_unique(text, "LoadLocalized package",
			"40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 98 F7 FF FF 48 81 EC");
		{
			const uintptr_t enum_device = find_unique(text, "DirectInput device enumeration callback",
				"48 8B C4 55 41 56 41 57 48 8D 68 A1 48 81 EC A0 00 00 00 48 C7 45 07 FE FF FF FF");
			sym.find_setup_by_guid = rip_operand(enum_device, 0xE9, { 0xE8 }, 5, "controller setup by GUID");
			sym.find_setup_by_name = rip_operand(enum_device, 0x144, { 0xE8 }, 5, "controller setup by name");
			// lea rdx, L"Xbox360.ini"
			const uintptr_t name = rip_operand(enum_device, 0x12A, { 0x48, 0x8D, 0x15 }, 7, "default XInput gamepad file");
			if (sym.find_setup_by_guid != 0 && sym.find_setup_by_name != 0 && name != 0 && wcscmp(reinterpret_cast<const wchar_t*>(name), L"Xbox360.ini") == 0)
			{
				sym.xinput_guid_lookup_return = enum_device + 0xEE;
				sym.xinput_name_lookup_return = enum_device + 0x149;
			}
			// Where it gives every player the setup of a pad that changed.
			const uintptr_t engine = rip_operand(enum_device, 0x179, { 0x48, 0x8B, 0x15 }, 7, "GEngine");
			const uintptr_t update_setup = rip_operand(enum_device, 0x1A2, { 0xE8 }, 5, "UpdateControllerSetup");
			const uintptr_t pads = rip_operand(update_setup, 0x20, { 0x48, 0x8B, 0x0D }, 7, "game controllers");
			// mov rcx, [rdx+GamePlayers] and cmp dword ptr [rcx+r8+connected], 0
			if (engine != 0 && pads != 0 && sigscan::bytes_at(enum_device + 0x190, { 0x48, 0x8B, 0x8A, 0xDC, 0x06, 0x00, 0x00 })
				&& sigscan::bytes_at(update_setup + 0x27, { 0x42, 0x83, 0xBC, 0x01, 0xA0, 0x02, 0x00, 0x00, 0x00 }))
			{
				sym.engine = reinterpret_cast<uint8_t* const*>(engine);
				sym.pads = reinterpret_cast<const ue3::TArray<uint8_t>*>(pads);
				sym.update_controller_setup = reinterpret_cast<UpdateControllerSetupFn>(update_setup);
				sym.poll_input = find_unique(text, "UWindowsClient viewport input",
					"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 08 FE FF FF 48 81 EC C0 02 00 00 48 C7 44 24 68 FE FF FF FF");
			}
		}
		sym.calc_scene_view = find_unique(text, "ULocalPlayer::CalcSceneView",
			"48 8B C4 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 A8 FD FF FF 48 81 EC 98 03 00 00");
		sym.perspective_matrix = rip_operand(sym.calc_scene_view, 0x68D, { 0xE8 }, 5, "FPerspectiveMatrix constructor");
		sym.render_base_pass = find_unique(text, "FSceneRenderer::RenderDPGBasePass",
			"48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 41 56 48 83 EC 30 45 33 F6 8B F2 48 8B D9 41 8B EE 44 39 71 74 7E ? "
			"48 89 7C 24 40 0F 1F 44 00 00 48 63 C5 8B D6");
		{
			// Whether to draw screen-space reflections: SSRQuality > 0 and the level allows it.
			// Not every build has them, so not finding it is no fault.
			sigscan::Pattern pattern;
			sigscan::parse("48 83 EC 28 83 3D ? ? ? ? 00 7E ? 48 8B 0D ? ? ? ? 48 85 C9 74 ? 33 D2 E8 ? ? ? ? 48 85 C0 74 ? 48 8B C8 E8 ? ? ? ? 85 C0 74 ? "
						   "B8 01 00 00 00 48 83 C4 28 C3",
				pattern);
			const std::vector<size_t> hits = sigscan::find_all(text.data, text.size, pattern);
			if (hits.size() == 1)
			{
				const uintptr_t enabled = reinterpret_cast<uintptr_t>(text.data) + hits[0];
				sym.reflections_enabled = reinterpret_cast<ReflectionsEnabledFn>(enabled);
				sym.level_reflects = rip_operand(enabled, 0x28, { 0xE8 }, 5, "level allows reflections");
				const uintptr_t march = find_unique(text, "reflection ray march",
					"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D 68 A1 48 81 EC F0 00 00 00 48 C7 45 F7 FE FF FF FF 48 89 58 18");
				sym.reflection_height = reinterpret_cast<float*>(rip_operand(march, 0x65, { 0x4C, 0x8D, 0x05 }, 7, "ScreenSpaceReflectionHeight"));
				sym.scene_targets = reinterpret_cast<const uint8_t*>(rip_operand(march, 0x1AB, { 0x48, 0x8D, 0x0D }, 7, "GSceneRenderTargets"));
				sym.resolve_scene_color = rip_operand(march, 0x1B2, { 0xE8 }, 5, "scene color resolve");
				// The base pass multiplies the view index by sizeof(FViewInfo): imul rdi, rax, size
				if (sym.render_base_pass != 0 && sigscan::bytes_at(sym.render_base_pass + 0x35, { 0x48, 0x69, 0xF8 }))
				{
					sym.view_size = *reinterpret_cast<const uint32_t*>(sym.render_base_pass + 0x38);
				}
				if (sym.view_size != 0 && sym.reflection_height != nullptr && sym.scene_targets != nullptr && sym.resolve_scene_color != 0)
				{
					sym.march_reflections = march;
				}
			}
			else
			{
				logx::write("  this build has no screen-space reflections");
			}
		}
		sym.render_group_end = find_unique(text, "FSceneRenderer::RenderDPGEnd",
			"48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70");
		{
			// Its operands are the FViewInfo offsets that ambient occlusion reads.
			const uintptr_t view_parameters = find_unique(text, "FD3D9DynamicRHI::SetViewParameters",
				"48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 41 56 48 83 EC 70 F3 0F 10 82 D0 02 00 00");
			if (view_parameters == 0 || !sigscan::bytes_at(view_parameters + 0x5A, { 0xF3, 0x0F, 0x10, 0x82, 0xFC, 0x03, 0x00, 0x00 })
				|| !sigscan::bytes_at(view_parameters + 0x163, { 0x4C, 0x8D, 0x83, 0x50, 0x05, 0x00, 0x00 })
				|| !sigscan::bytes_at(view_parameters + 0x180, { 0x4C, 0x8D, 0x83, 0x60, 0x05, 0x00, 0x00 }))
			{
				logx::write("FViewInfo is not laid out as expected; no ambient occlusion or depth of field");
				sym.render_base_pass = 0;
			}
		}
		{
			const uintptr_t render = find_unique(text, "FAmbientOcclusionSceneProxy::Render", "40 53 55 56 57 48 81 EC 88 00 00 00 49 8B 01 48 8B FA 49 8B D9");
			sym.occlusion_switches.mobile = reinterpret_cast<const int32_t*>(rip_operand(render, 0x37, { 0x39, 0x05 }, 6, "mobile emulation flag"));
			sym.occlusion_switches.effect = reinterpret_cast<const int32_t*>(rip_operand(render, 0x4B, { 0x39, 0x05 }, 6, "ambient occlusion effect flag"));
			sym.occlusion_switches.setting = reinterpret_cast<const int32_t*>(rip_operand(render, 0x57, { 0x39, 0x05 }, 6, "ambient occlusion setting"));
			// test byte ptr [r9+5ACh], 1
			if (sym.occlusion_switches.mobile != nullptr && sym.occlusion_switches.effect != nullptr && sym.occlusion_switches.setting != nullptr
				&& sigscan::bytes_at(render + 0x63, { 0x41, 0xF6, 0x81, 0xAC, 0x05, 0x00, 0x00, 0x01 }))
			{
				sym.render_occlusion = render;
			}
			sym.create_occlusion_proxy = find_unique(text, "UAmbientOcclusionEffect::CreateSceneProxy",
				"40 57 48 83 EC 30 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 40 48 8B DA 48 8B F9 48 85 D2 74 ? F6 42 0C 10");
		}
		{
			const uintptr_t add = find_unique(text, "FCanvas mask region", "48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 A0");
			const uintptr_t draw = find_unique(text, "mask region drawing", "40 53 48 83 EC 50 48 8B D9 0F 29 74 24 40");
			// cmp [rdi+6Ch], 0 to mov esi, [rdi+68h], and mov eax, [rdi+64h]
			const uintptr_t part = find_unique(text, "FCanvas::Flush split screen part",
				"83 7F 6C 00 0F 84 ? ? ? ? 4C 89 74 24 ? 8B 47 48 FF C8 48 98 48 8D 1C 80 48 C1 E3 04 48 03 5F 40 8B 77 68");
			// call [rax+4D0h]
			const uintptr_t clear = find_unique(text, "mask region clear", "48 81 EC 88 00 00 00 48 C7 44 24 40 FE FF FF FF");
			if (add != 0 && part != 0 && sigscan::bytes_at(part + 0x35, { 0x8B, 0x47, 0x64 })
				&& clear != 0 && sigscan::bytes_at(clear + 0x6F, { 0xFF, 0x90, 0xD0, 0x04, 0x00, 0x00 }))
			{
				sym.add_mask_region = add;
				sym.draw_mask_region = draw;
			}
		}
		{
			const uintptr_t view = find_unique(text, "AddViewInformation", "48 8B C4 53 48 81 EC 80 00 00 00 83 3D ? ? ? ? 00");
			// movaps xmm8, xmm3 and movaps xmm9, xmm2
			if (view != 0 && sigscan::bytes_at(view + 0x22, { 0x44, 0x0F, 0x28, 0xC3 }) && sigscan::bytes_at(view + 0x2B, { 0x44, 0x0F, 0x28, 0xCA }))
			{
				sym.add_streaming_view = view;
			}
		}
		sym.render_sprites = find_unique(text, "RenderBokehDOF", "4C 8B DC 57 41 56 41 57 48 81 EC 90 00 00 00 49 C7 43 98 FE FF FF FF");
		sym.construct_focus_proxy = find_unique(text, "FDOFAndBloomPostProcessSceneProxy constructor",
			"48 89 4C 24 08 57 48 83 EC 40 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 58 48 89 6C 24 60 48 89 74 24 68 49 8B D8 48 8B F2 48 8B F9");
		sym.largest_sprite = reinterpret_cast<float*>(rip_operand(sym.construct_focus_proxy, 0x309, { 0xF3, 0x0F, 0x10, 0x0D }, 8, "largest depth of field sprite"));
		{
			const uintptr_t scale = find_unique(text, "GetMaxDrawDistanceScale", "40 53 48 83 EC 20 48 8B D9 E8 ? ? ? ? 85 C0 74 ? F3 0F 10 83 ? 00 00 00 F3 0F 59 43 10");
			const uintptr_t cull = find_unique(text, "object draw distance check", "4C 8B DC 55 57 41 54 41 55 41 56 41 57 49 8D 6B A1");
			const uintptr_t instanced = find_unique(text, "instanced mesh parameters", "48 8B C4 48 89 58 10 55 57 41 56 48 81 EC 90 00 00 00");
			sym.system_settings = reinterpret_cast<const void*>(rip_operand(cull, 0x174, { 0x48, 0x8D, 0x0D }, 7, "GSystemSettings"));
			// mulss xmm0, [r14+40h]; minss xmm0, [r13+841Ch], then comiss xmm1, [r14+3Ch], and
			// mov rcx, [rbp+11Ch]
			if (scale != 0 && sym.system_settings != nullptr && sigscan::bytes_at(cull + 0x19A, { 0xF3, 0x41, 0x0F, 0x59, 0x46, 0x40, 0xF3, 0x41, 0x0F, 0x5D, 0x85, 0x1C, 0x84, 0x00, 0x00 })
				&& sigscan::bytes_at(cull + 0x1AF, { 0x41, 0x0F, 0x2F, 0x4E, 0x3C }))
			{
				sym.draw_distance_scale = scale;
				sym.cull_object = cull;
				const uintptr_t light = find_unique(text, "light draw distance check", "48 89 5C 24 08 48 89 74 24 10 57 48 81 EC 80 00 00 00 0F 29 74 24 70");
				const uintptr_t shadow = find_unique(text, "object shadow setup",
					"48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 08 FE FF FF 48 81 EC C0 02 00 00 48 C7 45 40 FE FF FF FF");
				const uintptr_t relevant = find_unique(text, "Hat_NPCManager::IsNPCRelevant", "40 56 41 56 48 83 EC 68 83 3D ? ? ? ? 00");
				const uintptr_t groups = find_unique(text, "Hat_NPCManager::UpdateGroups", "89 54 24 10 53 41 57");
				const struct
				{
					uintptr_t function;
					size_t call;
				} limits[] = { { cull, 0x180 }, { light, 0x73 }, { shadow, 0x1BD }, { relevant, 0x1F4 }, { groups, 0x1EF } };
				for (size_t i = 0; i < std::size(limits); ++i)
				{
					const uintptr_t call = limits[i].function + limits[i].call;
					if (limits[i].function != 0 && sigscan::bytes_at(call, { 0xE8 }) && sigscan::rip_target(call, 1, 5) == scale)
					{
						sym.draw_distance_returns[i] = call + 5;
					}
					else
					{
						logx::write("draw distance call %zu: not found, it keeps the game's setting", i);
					}
				}
				if (instanced != 0 && sigscan::bytes_at(instanced + 0x296, { 0x48, 0x8B, 0x8D, 0x1C, 0x01, 0x00, 0x00 }))
				{
					sym.set_instanced_mesh = instanced;
				}
			}
			else
			{
				logx::write("draw distance checks are not laid out as expected; the game's own are used");
			}
		}
		sym.gsys = reinterpret_cast<void**>(rip_operand(sym.localize, 0x61, { 0x48, 0x8B, 0x05 }, 7, "GSys"));
		{
			// lea rdx, L"Ambiguous package name: ..."; xor ecx, ecx; call appMsgf
			const uintptr_t site = find_unique(text, "ambiguous package message",
				"4C 0F 45 CB 45 85 FF 4C 0F 45 F7 4D 8B C6 48 8D 15 ? ? ? ? 33 C9 E8 ? ? ? ? 45 33 E4");
			const auto* message = site != 0 ? reinterpret_cast<const wchar_t*>(sigscan::rip_target(site + 0x0E, 3, 7)) : nullptr;
			if (message != nullptr && wcsncmp(message, L"Ambiguous package name", 22) == 0)
			{
				sym.ambiguous_package_msgf = site + 0x17;
			}
		}
		{
			const uintptr_t sort = find_unique(text, "UObject::execSort",
				"40 55 41 54 41 55 41 56 41 57 48 81 EC E0 00 00 00 48 8D 6C 24 30 48 C7 85 A0 00 00 00 FE FF FF FF");
			sym.gproperty = reinterpret_cast<uint8_t**>(rip_operand(sort, 0x5B, { 0x4C, 0x89, 0x25 }, 7, "GProperty"));
			sym.gprop_object = reinterpret_cast<void**>(rip_operand(sort, 0x62, { 0x48, 0x89, 0x0D }, 7, "GPropObject"));
			sym.natives = reinterpret_cast<NativeFn*>(rip_operand(sort, 0x78, { 0x4C, 0x8D, 0x2D }, 7, "GNatives"));
			sym.gprop_addr = reinterpret_cast<void**>(rip_operand(sort, 0xAD, { 0x4C, 0x8B, 0x3D }, 7, "GPropAddr"));
			sym.find_function = reinterpret_cast<FindFunctionFn>(rip_operand(sort, 0x164, { 0xE8 }, 5, "UObject::FindFunction"));
			sym.frame_vtable = reinterpret_cast<const void*>(rip_operand(sort, 0x294, { 0x48, 0x8D, 0x05 }, 7, "FFrame vftable"));
			// Its comparison call confirms the frame it builds matches this layout.
			if (sort != 0 && sym.gproperty != nullptr && sym.gprop_object != nullptr && sym.natives != nullptr && sym.gprop_addr != nullptr
				&& sym.find_function != nullptr && sym.frame_vtable != nullptr && sym.process_internal != 0
				&& rip_operand(sort, 0x2D0, { 0xE8 }, 5, "execSort ProcessInternal call") == sym.process_internal)
			{
				sym.exec_sort = sort;
			}
		}
		sym.mem_crc = find_unique(text, "appMemCrc", "45 33 C9 4C 63 D2 41 F7 D0 85 D2 7E ? 4C 8D 1D");
		sym.crc_table = reinterpret_cast<const uint32_t*>(rip_operand(sym.mem_crc, 0xD, { 0x4C, 0x8D, 0x1D }, 7, "GCRCTable"));
		sym.mod_info_for_class = find_unique(text, "AGameMod::GetModInfoForClass",
			"40 57 48 83 EC 40 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 50 48 89 74 24 58 48 8B FA 48 8B D9 48 8D 4C 24 28 E8 ? ? ? ? 90 33 C0 48 8B 4C 24 28 44 8B 4C 24");
		sym.mod_info_for_object = find_unique(text, "AGameMod::GetModInfoForObject",
			"40 56 57 41 56 48 83 EC 50 48 C7 44 24 28 FE FF FF FF 48 89 5C 24 70 48 89 AC 24 88 00 00 00 48 8B DA 48 8B F1 33 ED 89");
		sym.name_ctor = reinterpret_cast<NameCtorFn>(rip_operand(sym.mod_info_for_object, 0x70, { 0xE8 }, 5, "FName constructor"));
		sym.mod_array_destroy = reinterpret_cast<ModArrayDestroyFn>(rip_operand(sym.mod_info_for_object, 0x20D, { 0xE8 }, 5, "TArray<FGameModInfo> destructor"));
		// execGetModList: wrapper call at +0x3D, then the copy into the script's result at +0x49.
		const uintptr_t exec_get_mod_list = sym.exec_get_mod_list = find_unique(text, "AGameMod::execGetModList",
			"40 57 48 83 EC 40 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 50 49 8B D8 48 FF 42 24 48 8B 42 24 80");
		sym.mod_array_assign = rip_operand(exec_get_mod_list, 0x49, { 0xE8 }, 5, "TArray<FGameModInfo>::operator=");
		if (sym.mod_array_assign != 0)
		{
			sym.exec_get_mod_list_assign_return = exec_get_mod_list + 0x4E;
		}
		if (sym.get_mod_list != 0)
		{
			// GetModInfoForClass calls a one-line wrapper around GetLocallyInstalledModList.
			const uintptr_t wrapper = rip_operand(sym.mod_info_for_class, 0x24, { 0xE8 }, 5, "mod list wrapper");
			if (wrapper != 0 && sigscan::bytes_at(wrapper + 0x16, { 0xE8 }) && sigscan::rip_target(wrapper + 0x16, 1, 5) == sym.get_mod_list)
			{
				sym.class_lookup_mod_list_return = wrapper + 0x1B;
			}
			const uintptr_t call = sym.mod_info_for_object != 0 ? sym.mod_info_for_object + 0x14F : 0;
			if (call != 0 && sigscan::bytes_at(call, { 0xE8 }) && sigscan::rip_target(call, 1, 5) == sym.get_mod_list)
			{
				sym.object_lookup_mod_list_return = call + 5;
			}
		}

		// LoadPackage's own `call GetLocallyInstalledModList`; the fast lookup only answers
		// that caller.
		if (sym.load_package != 0 && sym.get_mod_list != 0)
		{
			const uintptr_t call = sym.load_package + 0x302;
			if (sigscan::bytes_at(call, { 0xE8 }) && sigscan::rip_target(call, 1, 5) == sym.get_mod_list)
			{
				sym.load_package_mod_list_return = call + 5;
			}
			else
			{
				logx::write("LoadPackage's mod list call is not at +0x302; fast lookup disabled");
			}
		}
	}

	static bool find_package_file_raw(const wchar_t* package_name, ue3::FString& out)
	{
		out = {};
		if (sym.package_file_cache == nullptr || *sym.package_file_cache == nullptr)
		{
			return false;
		}
		void* cache = *sym.package_file_cache;
		using FindFn = int32_t (*)(void* self, const wchar_t* name, const void* guid, ue3::FString* out, const wchar_t* language);
		auto find = reinterpret_cast<FindFn>((*reinterpret_cast<void***>(cache))[2]);
		return find(cache, package_name, nullptr, &out, nullptr) != 0;
	}

	bool find_package_file(const wchar_t* package_name, std::wstring& out_path)
	{
		ue3::FString found {};
		const bool ok = find_package_file_raw(package_name, found);
		out_path = ok ? found.c_str() : L"";
		free_string(found);
		return ok;
	}

	std::wstring find_package_file_full(const wchar_t* package_name)
	{
		ue3::FString found {};
		if (!find_package_file_raw(package_name, found))
		{
			free_string(found);
			return {};
		}
		ue3::FString full {};
		sym.to_full_path(&full, &found);
		std::wstring result = full.c_str();
		free_string(full);
		free_string(found);
		return result;
	}

	int64_t object_count()
	{
		return sym.objects != nullptr ? sym.objects->num : -1;
	}

	void free_string(ue3::FString& s)
	{
		if (s.data != nullptr && sym.app_free != nullptr)
		{
			sym.app_free(s.data);
		}
		s = {};
	}

	std::wstring object_name(const void* object)
	{
		if (object == nullptr || sym.name_to_string == nullptr)
		{
			return {};
		}
		ue3::FString name {};
		sym.name_to_string(static_cast<const uint8_t*>(object) + ue3::object::name, &name);
		std::wstring result = name.c_str();
		free_string(name);
		return result;
	}
}
