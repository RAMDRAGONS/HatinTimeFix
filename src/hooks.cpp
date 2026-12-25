#include "hooks.h"

#include "allocator.h"
#include "alloctrack.h"
#include "census.h"
#include "config.h"
#include "dof.h"
#include "drawdistance.h"
#include "gamepad.h"
#include "gpupasses.h"
#include "hudmask.h"
#include "log.h"
#include "locfiles.h"
#include "memcrc.h"
#include "modlist.h"
#include "occlusion.h"
#include "preload.h"
#include "profiler.h"
#include "reflections.h"
#include "sampler.h"
#include "sceneview.h"
#include "scriptfocus.h"
#include "scriptmodlist.h"
#include "scriptsort.h"
#include "sigscan.h"
#include "steamcache.h"
#include "texshare.h"
#include "cubecapture.h"
#include "texstream.h"
#include "ultrawide.h"
#include "usetrace.h"
#include "texstrip.h"

#include <MinHook.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <string>
#include <utility>

namespace hooks
{
	namespace
	{
		thread_local int load_package_depth = 0;
		// Filename of the innermost LoadPackage call on this thread, which is the package
		// LoadPackage's own GetLocallyInstalledModList call is looking up.
		thread_local const wchar_t* load_package_name = nullptr;
		int instance_all_mods_calls = 0;

		void* detour_load_package(void* outer, const wchar_t* filename, uint32_t flags)
		{
			const bool outermost = load_package_depth == 0;
			++load_package_depth;
			const wchar_t* previous_name = load_package_name;
			load_package_name = filename;

			alloctrack::PackageScope attribution(filename);
			const bool sample = outermost && config::profile && filename != nullptr;
			profiler::PackageSample before {};
			if (sample)
			{
				before = profiler::begin_package();
			}

			void* package = original::load_package(outer, filename, flags);

			if (sample)
			{
				profiler::end_package(before, filename);
			}
			if (outermost && config::allocator_collect && instance_all_mods_calls > 0)
			{
				allocator::maybe_collect("after a package load in game", 10.0);
			}
			if (outermost && config::census && instance_all_mods_calls > 0)
			{
				census::maybe_report("after a package load in game", 60.0);
			}
			load_package_name = previous_name;
			--load_package_depth;
			return package;
		}

		uint64_t detour_preload_startup_package(const wchar_t* package_name)
		{
			if (package_name != nullptr && preload::on_preload_request(package_name))
			{
				return 0;
			}
			alloctrack::ZoneScope zone("[startup package read buffer]");
			return original::preload_startup_package(package_name);
		}

		uint64_t detour_get_startup_package_names(ue3::TArray<ue3::FString>* out, const wchar_t* engine_ini, int32_t creating_hashes)
		{
			const uint64_t result = original::get_startup_package_names(out, engine_ini, creating_hashes);
			modlist::on_startup_package_names(out);
			return result;
		}

		uint64_t detour_load_startup_packages(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
		{
			uint64_t result;
			{
				profiler::Phase phase("LoadStartupPackages");
				result = original::load_startup_packages(a, b, c, d);
			}
			preload::on_startup_packages_done();
			return result;
		}

		// The argument of the GetModInfoForClass / GetModInfoForObject call running on this
		// thread, for its nested GetLocallyInstalledModList call.
		thread_local const void* class_lookup = nullptr;
		thread_local const void* object_lookup = nullptr;
		thread_local bool script_get_mod_list = false;

		void detour_exec_get_mod_list(void* object, uint8_t* frame, void* result)
		{
			script_get_mod_list = true;
			original::exec_get_mod_list(object, frame, result);
			script_get_mod_list = false;
		}

		uint32_t detour_mod_info_for_class(const void* mod_class, uint8_t* info)
		{
			const void* previous = class_lookup;
			class_lookup = mod_class;
			const uint32_t result = original::mod_info_for_class(mod_class, info);
			class_lookup = previous;
			return result;
		}

		uint8_t* detour_mod_info_for_object(uint8_t* out, const void* object)
		{
			const void* previous = object_lookup;
			object_lookup = object;
			uint8_t* result = original::mod_info_for_object(out, object);
			object_lookup = previous;
			return result;
		}

		void detour_mod_array_assign(ue3::TArray<uint8_t>* dst, ue3::TArray<uint8_t>* src)
		{
			// execGetModList copies a temporary list into the script's result and then
			// destroys the temporary; handing its buffer over instead skips a full deep copy
			// and destruction of every mod's info.
			if (dst != src && reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == game::sym.exec_get_mod_list_assign_return)
			{
				game::sym.mod_array_destroy(dst);
				*dst = *src;
				*src = {};
				return;
			}
			original::mod_array_assign(dst, src);
		}

		ue3::TArray<uint8_t>* detour_get_mod_list(ue3::TArray<uint8_t>* out, uint32_t load_package)
		{
			const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
			// Mirrors the function's own test for whether it rebuilds or copies the cache.
			const int32_t state = game::sym.mod_list_state != nullptr ? *game::sym.mod_list_state : -1;
			const int32_t forced = game::sym.mod_list_forced != nullptr ? *game::sym.mod_list_forced : 0;
			const bool rebuild = state != 2 && (state != 1 || load_package != 0) && forced == 0;

			const double start = logx::now();
			if (config::fast_load_package_lookup && !rebuild && load_package == 0 && state >= 0
				&& caller == game::sym.load_package_mod_list_return && load_package_name != nullptr
				&& modlist::fast_lookup_available())
			{
				modlist::fast_lookup(out, load_package_name);
				profiler::record_mod_list(profiler::ModListCall::FastLookup, logx::now() - start, out->num);
				return out;
			}
			if (config::fast_load_package_lookup && !rebuild && state >= 0 && modlist::fast_lookup_available())
			{
				if (class_lookup != nullptr && caller == game::sym.class_lookup_mod_list_return)
				{
					modlist::class_lookup(out, class_lookup);
					profiler::record_mod_list(profiler::ModListCall::ClassLookup, logx::now() - start, out->num);
					return out;
				}
				if (script_get_mod_list && config::prepare_script_copies && caller == game::sym.class_lookup_mod_list_return && scriptmodlist::take(out))
				{
					profiler::record_mod_list(profiler::ModListCall::ScriptPrepared, logx::now() - start, out->num);
					return out;
				}
				if (object_lookup != nullptr && caller == game::sym.object_lookup_mod_list_return)
				{
					// The engine matches the outermost package's name.
					const void* outermost = object_lookup;
					while (const void* outer = ue3::object::field<const void*>(outermost, ue3::object::outer))
					{
						outermost = outer;
					}
					modlist::package_name_lookup(out, ue3::object::field<uint64_t>(outermost, ue3::object::name));
					profiler::record_mod_list(profiler::ModListCall::ObjectLookup, logx::now() - start, out->num);
					return out;
				}
			}

			ue3::TArray<uint8_t>* result;
			if (rebuild)
			{
				locfiles::invalidate();
			}
			if (rebuild && config::cache_steam_queries)
			{
				steamcache::RebuildScope scope;
				result = original::get_mod_list(out, load_package);
			}
			else
			{
				result = original::get_mod_list(out, load_package);
			}
			const profiler::ModListCall kind = !rebuild ? profiler::ModListCall::CachedCopy
				: load_package != 0 ? profiler::ModListCall::RebuildLoadClasses : profiler::ModListCall::Rebuild;
			profiler::record_mod_list(kind, logx::now() - start, out->num);
			return result;
		}

		int32_t detour_get_mod_info_from_file(ue3::FString* path, ue3::FString* package_name, uint8_t* info, int32_t load_package)
		{
			// Copied first: the callee owns and frees the by-value FStrings.
			const std::wstring mod_path = path != nullptr ? path->c_str() : L"";
			if (load_package != 0 && config::skip_disabled_mods && modlist::is_disabled_path(mod_path))
			{
				// Its packages were left out of startup; loading ModClass here would bring
				// them in after the root-set snapshot, unrooted, while LoadedGameMods and
				// GetAllScriptClasses' cache keep raw pointers to the class.
				load_package = 0;
			}
			const double start = logx::now();
			const int32_t result = original::get_mod_info_from_file(path, package_name, info, load_package);
			if (config::cache_steam_queries)
			{
				// The game fetches its ISteamUGC pointer on first use, inside this call.
				steamcache::attach();
			}
			if (config::profile)
			{
				profiler::record_mod_info(mod_path, load_package != 0, logx::now() - start);
			}
			return result;
		}

		uint64_t detour_create_loader(uint8_t* linker)
		{
			alloctrack::install_preload_hook(linker);
			const bool has_loader = *reinterpret_cast<void**>(linker + ue3::linker::loader) != nullptr;
			const auto& filename = *reinterpret_cast<const ue3::FString*>(linker + ue3::linker::filename);
			if (has_loader || filename.num <= 1 || filename.num > 4096)
			{
				return original::create_loader(linker);
			}
			preload::provide(linker);
			return original::create_loader(linker);
		}

		void detour_bulk_serialize(uint8_t* bulk, uint8_t* archive, void* owner, uintptr_t a4, uint32_t index, int32_t skip)
		{
			// Skipping seeks past the payload and leaves the bulk data empty.
			if (config::strip_source_art && texstrip::is_source_art(bulk))
			{
				original::bulk_serialize(bulk, archive, owner, a4, index, 1);
				texstrip::on_source_art_skipped(bulk);
				return;
			}
			if ((config::stream_mod_textures || config::load_mod_sounds_on_demand) && skip == 0)
			{
				const wchar_t* loading = loading_package();
				if (loading != nullptr && modlist::is_mod_startup_package(loading)
					&& texstream::try_defer(bulk, archive, static_cast<uint8_t*>(owner), a4, index))
				{
					if (config::census)
					{
						census::on_bulk_serialized(bulk, archive, owner);
					}
					return;
				}
			}
			original::bulk_serialize(bulk, archive, owner, a4, index, skip);
			if (config::census)
			{
				census::on_bulk_serialized(bulk, archive, owner);
			}
		}

		uint32_t detour_config_get_int(void* config, const wchar_t* section, const wchar_t* key, int32_t* value, const void* filename)
		{
			const uint32_t found = original::config_get_int(config, section, key, value, filename);
			if (section != nullptr && key != nullptr && _wcsicmp(key, L"PoolSize") == 0 && _wcsicmp(section, L"TextureStreaming") == 0)
			{
				*value = texstream::pool_size(found != 0 ? *value : 0);
				return 1;
			}
			return found;
		}

		uint8_t* detour_texture_create_resource(uint8_t* texture)
		{
			texstream::CreateScope scope(texture);
			return original::texture_create_resource(texture);
		}

		void* detour_construct_object(void* klass, void* outer, uint64_t name, uint64_t flags, void* object_template, void* error, void* subobject_root,
			void* instance_graph)
		{
			usetrace::on_construct(klass);
			return original::construct_object(klass, outer, name, flags, object_template, error, subobject_root, instance_graph);
		}

		void* detour_load_object(void* klass, void* outer, const wchar_t* name, const wchar_t* filename, uint32_t flags, void* sandbox, int32_t reconcile)
		{
			void* found = original::load_object(klass, outer, name, filename, flags, sandbox, reconcile);
			usetrace::on_loaded_by_name(found);
			return found;
		}

		void* detour_create_import(uint8_t* linker, int32_t index)
		{
			void* object = original::create_import(linker, index);
			usetrace::on_import(linker, object);
			return object;
		}

		ue3::TArray<void*>* detour_get_all_script_classes(ue3::TArray<void*>* out, const ue3::FString* base)
		{
			ue3::TArray<void*>* classes = original::get_all_script_classes(out, base);
			usetrace::on_enumerated(base, classes);
			return classes;
		}

		void detour_capture_scene_cube(uint8_t* probe, void* view_family)
		{
			cubecapture::Scope scope(probe);
			original::capture_scene_cube(probe, view_family);
		}

		thread_local float view_widening = 1.0f;

		bool fits_screen()
		{
			return config::widen_view || config::fit_dialogue || config::fit_hud || config::fit_menus;
		}

		void* detour_calc_scene_view(uint8_t* player, void* family, void* location, void* rotation, void* viewport, void* drawer)
		{
			if (fits_screen())
			{
				view_widening = ultrawide::begin_view(player, viewport);
			}
			if (config::dof_fix_focus)
			{
				scriptfocus::update();
			}
			void* view = original::calc_scene_view(player, family, location, rotation, viewport, drawer);
			view_widening = 1.0f;
			if (view != nullptr && original::draw_distance_scale != nullptr)
			{
				drawdistance::extend_detail(static_cast<uint8_t*>(view));
			}
			return view;
		}

		void* detour_perspective_matrix(void* out, float half_fov_x, float half_fov_y, float mult_x, float mult_y, float min_z, float max_z)
		{
			// mult_x is 1 when the horizontal FOV is the fixed one. The other setting in the
			// engine's ini already widens the view with the screen.
			if (mult_x == 1.0f)
			{
				mult_x /= view_widening;
				mult_y /= view_widening;
			}
			return original::perspective_matrix(out, half_fov_x, half_fov_y, mult_x, mult_y, min_z, max_z);
		}

		thread_local void* xinput_pad_match = nullptr;

		void* detour_find_setup_by_guid(void* setups, const void* guid)
		{
			void* found = original::find_setup_by_guid(setups, guid);
			if (reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == game::sym.xinput_guid_lookup_return)
			{
				xinput_pad_match = found;
			}
			return found;
		}

		void* detour_find_setup_by_name(void* setups, ue3::FString* name)
		{
			void* found = original::find_setup_by_name(setups, name);
			if (reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == game::sym.xinput_name_lookup_return)
			{
				found = gamepad::choose_setup(xinput_pad_match, found);
				xinput_pad_match = nullptr;
			}
			return found;
		}

		uint64_t detour_poll_input(void* viewport, float delta_time)
		{
			gamepad::before_poll();
			const uint64_t result = original::poll_input(viewport, delta_time);
			gamepad::after_poll();
			return result;
		}

		void detour_load_bulk_data(uint8_t* bulk, void* dest)
		{
			if (!texstream::load(bulk, dest))
			{
				original::load_bulk_data(bulk, dest);
			}
		}

		uint64_t detour_queue_io_request(void* io, const void* filename, int32_t offset, int32_t size, int32_t uncompressed_size, void* dest,
			int32_t compression, volatile int32_t* counter, int32_t priority)
		{
			uint64_t id = 0;
			if (texstream::queue_read(static_cast<const ue3::FString*>(filename), static_cast<uint32_t>(offset), static_cast<uint32_t>(size),
					static_cast<uint32_t>(uncompressed_size), dest, static_cast<uint32_t>(compression), counter, id))
			{
				return id;
			}
			return original::queue_io_request(io, filename, offset, size, uncompressed_size, dest, compression, counter, priority);
		}

		ue3::FString* detour_localize(ue3::FString* out, const wchar_t* section, const wchar_t* key, const wchar_t* package, const wchar_t* lang, int32_t optional)
		{
			locfiles::PathScope scope(package, lang);
			return original::localize(out, section, key, package, lang, optional);
		}

		void detour_load_localized(uintptr_t a, const wchar_t* package, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f)
		{
			locfiles::PathScope scope(package, L"INT");
			original::load_localized(a, package, c, d, e, f);
		}

		void* detour_config_find(void* config, const wchar_t* filename, int32_t create)
		{
			if (create != 0)
			{
				locfiles::note_created(filename);
			}
			else if (locfiles::known_missing(filename))
			{
				return nullptr;
			}
			return original::config_find(config, filename, create);
		}

		void detour_texture_serialize(uint8_t* texture, uint8_t* archive)
		{
			{
				texstrip::TextureScope scope(texture, archive);
				original::texture_serialize(texture, archive);
			}
			const wchar_t* loading = loading_package();
			if (config::share_identical_textures && ue3::object::field<int32_t>(archive, ue3::archive::is_loading) != 0 && loading != nullptr
				&& modlist::is_mod_startup_package(loading))
			{
				texshare::note_texture(texture);
			}
		}

		void detour_texture_init_rhi(uint8_t* resource)
		{
			texshare::InitScope scope(resource);
			original::texture_init_rhi(resource);
		}

		void** detour_create_texture2d(void* rhi, void** out, uint32_t size_x, uint32_t size_y, uint32_t format, uint32_t num_mips, uint32_t flags, void* bulk_data)
		{
			if (bulk_data == nullptr && texshare::try_share(rhi, out, size_x, size_y, format, num_mips, flags))
			{
				return out;
			}
			return original::create_texture2d(rhi, out, size_x, size_y, format, num_mips, flags, bulk_data);
		}

		// While busy, the rendering thread ticks its tickables (the loading screen, which draws and
		// presents a frame) after every 300 commands, and only applies the tick rate limit when
		// idle. Map loads queue commands faster than that, so the thread spent most of a load
		// presenting and the game thread waited behind it. Marking the thread idle for the call
		// applies the engine's own limit during loads; the game thread's per-frame tick outside
		// loads is left alone.
		uint64_t detour_update_viewport_device(void* viewport)
		{
			profiler::Phase phase("D3D9 viewport device update (the first one creates every render resource)");
			auto* rhi = static_cast<uint8_t*>(viewport);
			if (*reinterpret_cast<const int32_t*>(rhi + ue3::rhi_device::viewport_count) == 0)
			{
				occlusion::device_changed(nullptr);
				dof::device_changed(nullptr);
				gpupasses::device_changed(nullptr);
			}
			if (original::march_reflections != nullptr)
			{
				reflections::before_device_update(rhi);
			}
			if (original::render_occlusion != nullptr)
			{
				occlusion::before_device_creation(*reinterpret_cast<IDirect3D9**>(rhi + ue3::rhi_device::direct3d),
					*reinterpret_cast<IDirect3D9Ex**>(rhi + ue3::rhi_device::direct3d_ex));
			}
			const uint64_t result = original::update_viewport_device(viewport);
			auto* device = *reinterpret_cast<IDirect3DDevice9**>(rhi + ue3::rhi_device::device);
			if (original::render_occlusion != nullptr)
			{
				occlusion::device_changed(device);
			}
			if (original::render_sprites != nullptr)
			{
				dof::device_changed(device);
			}
			if (original::march_reflections != nullptr)
			{
				reflections::after_device_update(rhi);
			}
			gpupasses::device_changed(device);
			return result;
		}

		uint64_t detour_render_base_pass(uint8_t* scene_renderer, uint32_t group)
		{
			config::reload_effects();
			reflections::begin_base_pass(scene_renderer, group);
			occlusion::begin_base_pass(group);
			const uint64_t result = original::render_base_pass(scene_renderer, group);
			reflections::end_base_pass();
			return result;
		}

		uint64_t detour_render_group_end(uint8_t* scene_renderer, uint32_t group, int32_t is_last, int32_t velocities)
		{
			reflections::before_translucency(group);
			const uint64_t result = original::render_group_end(scene_renderer, group, is_last, velocities);
			reflections::end_group(scene_renderer, group);
			occlusion::end_group(group);
			return result;
		}

		int32_t detour_level_reflects(void* world_info)
		{
			return config::reflections_in_all_levels ? 1 : original::level_reflects(world_info);
		}

		uint64_t detour_march_reflections(uint8_t* scene_renderer, uint32_t group, int32_t before_base_pass)
		{
			reflections::begin_march(scene_renderer, before_base_pass != 0);
			const uint64_t result = original::march_reflections(scene_renderer, group, before_base_pass);
			reflections::end_march();
			return result;
		}

		uint64_t detour_resolve_scene_color(uint8_t* scene_targets)
		{
			const uint64_t result = original::resolve_scene_color(scene_targets);
			reflections::scene_color_resolved(original::render_base_pass);
			return result;
		}

		uint64_t detour_render_occlusion(uint8_t* proxy, void* scene, uint32_t group, uint8_t* view)
		{
			using namespace sceneview;
			occlusion::prepare_view(view);
			const game::OcclusionSwitches& switches = game::sym.occlusion_switches;
			if (*switches.mobile == 0 && *switches.effect != 0 && *switches.setting != 0 && (view[view_effect_flags] & 1) != 0
				&& (read<uint64_t>(read<const uint8_t*>(view, view_family), family_show_flags) & show_ambient_occlusion) != 0
				&& read<float>(proxy, occlusion::proxy_minimum) < 1.0f && occlusion::render(proxy, view))
			{
				return 1;
			}
			return original::render_occlusion(proxy, scene, group, view);
		}

		void* detour_create_occlusion_proxy(void* effect, const uint8_t* level_settings)
		{
			return original::create_occlusion_proxy(effect, config::occlusion_in_all_levels ? nullptr : level_settings);
		}

		uint64_t detour_render_sprites(void* scope, uint8_t* view, const float* focus, float size, int32_t quality, void* texture, int32_t adaptive)
		{
			dof::begin_sprites(view, *reinterpret_cast<const dof::Focus*>(focus), size);
			const uint64_t result = original::render_sprites(scope, view, focus, size, quality, texture, adaptive);
			dof::end_sprites();
			return result;
		}

		uint8_t* detour_construct_focus_proxy(uint8_t* proxy, const uint8_t* effect, const uint8_t* level_settings)
		{
			if (!config::dof_enabled)
			{
				return original::construct_focus_proxy(proxy, effect, level_settings);
			}
			// Larger blurs would get the Standard one at half the size, to save the sprites' cost.
			float& limit = *game::sym.largest_sprite;
			const float game_limit = std::exchange(limit, std::numeric_limits<float>::max());
			uint8_t* result = original::construct_focus_proxy(proxy, effect, level_settings);
			limit = game_limit;
			// The setting only zeroes the amounts when it is off. Without a size the passes are
			// skipped too.
			const auto amount = [proxy](size_t field) { return *reinterpret_cast<const float*>(proxy + field); };
			if (amount(dof::proxy_most_near) <= 0.0f && amount(dof::proxy_most_far) <= 0.0f && amount(dof::proxy_least) <= 0.0f)
			{
				*reinterpret_cast<float*>(proxy + dof::proxy_kernel_size) = 0.0f;
			}
			else if (*reinterpret_cast<const int32_t*>(proxy + dof::proxy_type) == 0)
			{
				// The width of its filter grows with the square root of this.
				*reinterpret_cast<float*>(proxy + dof::proxy_kernel_size) *= config::dof_size * config::dof_size;
			}
			return result;
		}

		float detour_draw_distance_scale(const void* settings)
		{
			const float scale = original::draw_distance_scale(settings);
			const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
			const auto& limits = game::sym.draw_distance_returns;
			return std::find(std::begin(limits), std::end(limits), caller) != std::end(limits) ? drawdistance::scale(scale) : scale;
		}

		uint64_t detour_cull_object(uint8_t* culler, uint8_t** entry)
		{
			drawdistance::ObjectScope scope(*entry, original::draw_distance_scale(game::sym.system_settings));
			return original::cull_object(culler, entry);
		}

		uint64_t detour_set_instanced_mesh(void* parameters, void* shader, uint8_t* mesh, int32_t element, const uint8_t* view)
		{
			drawdistance::InstanceScope scope(mesh, original::draw_distance_scale(game::sym.system_settings));
			return original::set_instanced_mesh(parameters, shader, mesh, element, view);
		}

		// The engine works out the size with the zoom but picks texture detail by the one without.
		uint64_t detour_add_streaming_view(void* manager, const float* origin, float screen_size, float fov_screen_size, float boost,
			int32_t override_location, float duration)
		{
			return original::add_streaming_view(manager, origin, std::max(screen_size, fov_screen_size), fov_screen_size, boost, override_location, duration);
		}

		void detour_add_mask_region(uint8_t* canvas, const float* region)
		{
			const hudmask::Region cut(canvas, region);
			original::add_mask_region(canvas, cut.get());
		}

		void detour_draw_mask_region(uint8_t* region)
		{
			hudmask::clear();
			original::draw_mask_region(region);
		}

		uint64_t detour_add_shader(void* shader_type, uint8_t* shader)
		{
			const uint64_t result = original::add_shader(shader_type, shader);
			census::on_shader_added(shader);
			return result;
		}

		// Set by the shader cache's FindId call, read by the Serialize call that follows it.
		thread_local bool material_map_registered = false;
		thread_local bool merging_material_map = false;
		thread_local uint64_t merged_shaders = 0;
		thread_local uint64_t merged_mesh_maps = 0;

		void* detour_find_material_map(const void* static_parameters, int32_t platform)
		{
			void* found = original::find_material_map(static_parameters, platform);
			if (reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == game::sym.load_shader_cache + 0x632)
			{
				material_map_registered = found != nullptr;
			}
			return found;
		}

		uint64_t detour_serialize_material_map(void* map, void* archive)
		{
			if (reinterpret_cast<uintptr_t>(__builtin_return_address(0)) != game::sym.load_shader_cache + 0x692)
			{
				return original::serialize_material_map(map, archive);
			}
			const double start = logx::now();
			const uint64_t result = original::serialize_material_map(map, archive);
			census::on_material_map_loaded(material_map_registered, logx::now() - start);
			material_map_registered = false;
			return result;
		}

		void* detour_merge_material_map(void* into, void* from)
		{
			merging_material_map = true;
			merged_shaders = 0;
			merged_mesh_maps = 0;
			void* result = original::merge_material_map(into, from);
			merging_material_map = false;
			census::on_material_map_merged(merged_shaders, merged_mesh_maps);
			return result;
		}

		uint64_t detour_merge_add_shader(void* map, void* type, void* shader)
		{
			merged_shaders += merging_material_map;
			return original::merge_add_shader(map, type, shader);
		}

		uint64_t detour_merge_add_mesh_shader(void* map, void* type, void* shader)
		{
			merged_shaders += merging_material_map;
			return original::merge_add_mesh_shader(map, type, shader);
		}

		uint64_t detour_merge_add_mesh_map(void* mesh_map, void* from)
		{
			merged_mesh_maps += merging_material_map;
			return original::merge_add_mesh_map(mesh_map, from);
		}

		uint8_t* detour_serialize_shader_ref(uint8_t* archive, void** shader)
		{
			if (ue3::object::field<int32_t>(archive, ue3::archive::is_loading) != 0)
			{
				census::on_shader_ref();
			}
			return original::serialize_shader_ref(archive, shader);
		}

		void detour_tick_rendering_tickables()
		{
			int32_t& idle = *game::sym.render_thread_idle;
			if (*game::sym.tick_during_load == 0 || idle != 0)
			{
				original::tick_rendering_tickables();
				return;
			}
			idle = 1;
			original::tick_rendering_tickables();
			idle = 0;
		}

		// execVirtualFunction's three lookups always ask for the same class names.
		void* virtual_call_classes[3] = {};

		void* detour_static_find_object(void* klass, intptr_t outer, const wchar_t* name, int32_t exact_class)
		{
			const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
			const uintptr_t* returns = game::sym.virtual_call_lookup_returns;
			const int slot = !config::cache_virtual_call_lookups || game::sym.objects == nullptr ? -1
				: caller == returns[0] ? 0 : caller == returns[1] ? 1 : caller == returns[2] ? 2 : -1;
			if (slot < 0)
			{
				void* found = original::static_find_object(klass, outer, name, exact_class);
				if (config::trace_mod_use)
				{
					usetrace::on_found_by_name(found);
				}
				return found;
			}
			// Still the same live object: its GObjObjects slot points back at it.
			void* cached = virtual_call_classes[slot];
			if (cached != nullptr)
			{
				const int32_t index = ue3::object::field<int32_t>(cached, ue3::object::index);
				const ue3::TArray<void*>& objects = *game::sym.objects;
				if (index >= 0 && index < objects.num && objects.data[index] == cached)
				{
					return cached;
				}
			}
			void* found = original::static_find_object(klass, outer, name, exact_class);
			virtual_call_classes[slot] = found;
			return found;
		}

		void detour_process_internal(void* object, uint8_t* frame, void* result)
		{
			if (GetCurrentThreadId() != sampler::game_thread_id)
			{
				original::process_internal(object, frame, result);
				return;
			}
			sampler::ScriptStack& stack = sampler::script_stack;
			const int32_t depth = stack.depth;
			if (depth < sampler::ScriptStack::capacity)
			{
				stack.functions[depth] = ue3::object::field<const void*>(frame, ue3::frame::node);
			}
			stack.depth = depth + 1;
			original::process_internal(object, frame, result);
			stack.depth = depth;
		}

		uint64_t detour_pre_init(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
		{
			if (config::track_allocations)
			{
				alloctrack::install();
			}
			if (config::sample_startup || config::sample_map_loads || config::capture_key != 0)
			{
				sampler::set_game_thread();
			}
			if (config::sample_startup)
			{
				sampler::start();
			}
			if (config::capture_key != 0)
			{
				sampler::watch_hotkey(config::capture_key);
			}
			profiler::Phase phase("FEngineLoop::PreInit");
			return original::pre_init(a, b, c, d);
		}

		bool sampling_until_first_map = false;

		uint64_t detour_finish_initial_load(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
		{
			uint64_t result;
			{
				profiler::Phase phase("root set snapshot (end of initial load)");
				result = original::finish_initial_load(a, b, c, d);
			}
			sampler::stop_and_report("engine init and startup packages");
			if (config::share_identical_textures)
			{
				texshare::prepare();
			}
			// Mod textures upload once the viewport creates the device, after the initial load.
			sampling_until_first_map = config::sample_startup && sampler::start();
			if (config::allocator_collect)
			{
				allocator::collect("initial load finished");
			}
			profiler::summary("initial load finished");
			if (config::census)
			{
				census::report("initial load finished");
			}
			return result;
		}

		uint32_t detour_load_map(void* engine, const uint8_t* url, void* pending, ue3::FString* error)
		{
			const std::string label = "LoadMap " + logx::narrow(reinterpret_cast<const ue3::FString*>(url + ue3::url::map)->c_str());
			if (sampling_until_first_map)
			{
				sampling_until_first_map = false;
				sampler::stop_and_report("from the initial load to the first map load");
			}
			const bool sampling = config::sample_map_loads && sampler::start();
			uint32_t result;
			{
				profiler::Phase phase(label.c_str());
				result = original::load_map(engine, url, pending, error);
			}
			if (sampling)
			{
				sampler::stop_and_report(label.c_str());
			}
			return result;
		}

		uint64_t detour_collect_garbage(uint64_t keep_flags, int32_t full_purge)
		{
			const double start = logx::now();
			const uint64_t result = original::collect_garbage(keep_flags, full_purge);
			const double seconds = logx::now() - start;
			profiler::record_gc(seconds);
			logx::write("garbage collection: %.3f s, %lld objects left", seconds, static_cast<long long>(game::object_count()));
			return result;
		}

		uint32_t detour_render_thread_init(void* runnable)
		{
			sampler::set_render_thread();
			return original::render_thread_init(runnable);
		}

		uint64_t detour_instance_all_mods(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
		{
			uint64_t result;
			{
				profiler::Phase phase("InstanceAllModsStatic");
				result = original::instance_all_mods(a, b, c, d);
			}
			if (config::allocator_collect)
			{
				allocator::maybe_collect("InstanceAllMods", 10.0);
			}
			if (++instance_all_mods_calls == 1)
			{
				profiler::summary("first InstanceAllMods (title screen)");
			}
			if (config::census)
			{
				census::report(instance_all_mods_calls == 1 ? "first InstanceAllMods (title screen)" : "InstanceAllMods");
			}
			return result;
		}

		template <class Fn>
		bool create(uintptr_t target, void* detour, Fn& original_out, const char* name)
		{
			if (target == 0)
			{
				logx::write("hook %s: target not found, skipped", name);
				return false;
			}
			void* trampoline = nullptr;
			const MH_STATUS status = MH_CreateHook(reinterpret_cast<void*>(target), detour, &trampoline);
			if (status != MH_OK)
			{
				logx::write("hook %s: MH_CreateHook failed (%s)", name, MH_StatusToString(status));
				return false;
			}
			MH_QueueEnableHook(reinterpret_cast<void*>(target));
			original_out = reinterpret_cast<Fn>(trampoline);
			return true;
		}
	}

	const wchar_t* loading_package()
	{
		return load_package_name;
	}

	bool install()
	{
		const MH_STATUS init = MH_Initialize();
		if (init != MH_OK)
		{
			logx::write("MH_Initialize failed (%s)", MH_StatusToString(init));
			return false;
		}
		const auto& s = game::sym;
		const bool engine_alloc = s.app_free != nullptr && s.mod_info_dtor != nullptr;

		// Mod list bookkeeping that the other features read.
		const bool mod_list = engine_alloc && create(s.get_mod_list, reinterpret_cast<void*>(&detour_get_mod_list), original::get_mod_list, "GetLocallyInstalledModList");
		if (mod_list)
		{
			create(s.get_startup_package_names, reinterpret_cast<void*>(&detour_get_startup_package_names), original::get_startup_package_names, "GetStartupPackageNames");
			if (config::fast_load_package_lookup && s.class_lookup_mod_list_return != 0)
			{
				create(s.mod_info_for_class, reinterpret_cast<void*>(&detour_mod_info_for_class), original::mod_info_for_class, "AGameMod::GetModInfoForClass");
			}
			if (config::fast_load_package_lookup && s.exec_get_mod_list_assign_return != 0 && s.mod_array_destroy != nullptr)
			{
				create(s.mod_array_assign, reinterpret_cast<void*>(&detour_mod_array_assign), original::mod_array_assign, "TArray<FGameModInfo>::operator=");
				if (config::prepare_script_copies && s.class_lookup_mod_list_return != 0)
				{
					create(s.exec_get_mod_list, reinterpret_cast<void*>(&detour_exec_get_mod_list), original::exec_get_mod_list, "AGameMod::execGetModList");
				}
			}
			if (config::fast_load_package_lookup && s.object_lookup_mod_list_return != 0 && s.name_ctor != nullptr)
			{
				create(s.mod_info_for_object, reinterpret_cast<void*>(&detour_mod_info_for_object), original::mod_info_for_object, "AGameMod::GetModInfoForObject");
			}
		}
		create(s.load_package, reinterpret_cast<void*>(&detour_load_package), original::load_package, "UObject::LoadPackage");
		create(s.load_startup_packages, reinterpret_cast<void*>(&detour_load_startup_packages), original::load_startup_packages, "LoadStartupPackages");

		if (config::mod_preload_window_mb >= 0)
		{
			if (mod_list && s.package_file_cache != nullptr && original::get_startup_package_names != nullptr && original::load_package != nullptr)
			{
				create(s.create_loader, reinterpret_cast<void*>(&detour_create_loader), original::create_loader, "ULinkerLoad::CreateLoader");
				if (original::create_loader != nullptr)
				{
					create(s.preload_startup_package, reinterpret_cast<void*>(&detour_preload_startup_package), original::preload_startup_package, "PreloadStartupPackage");
				}
			}
			if (original::preload_startup_package == nullptr)
			{
				logx::write("package preloading unavailable: the engine loads packages itself");
			}
		}
		if (config::track_allocations && original::create_loader == nullptr)
		{
			create(s.create_loader, reinterpret_cast<void*>(&detour_create_loader), original::create_loader, "ULinkerLoad::CreateLoader");
		}

		if (config::skip_disabled_mods || config::profile || config::cache_steam_queries)
		{
			create(s.get_mod_info_from_file, reinterpret_cast<void*>(&detour_get_mod_info_from_file), original::get_mod_info_from_file, "GetGameModInfoFromFile");
		}
		if (config::skip_disabled_mods && (original::get_startup_package_names == nullptr || original::get_mod_info_from_file == nullptr))
		{
			logx::write("SkipDisabledMods needs both GetStartupPackageNames and GetGameModInfoFromFile; disabled");
			config::skip_disabled_mods = false;
		}
		if (config::fast_load_package_lookup && !(mod_list && original::load_package != nullptr && modlist::fast_lookup_available()))
		{
			logx::write("FastLoadPackageLookup unavailable");
			config::fast_load_package_lookup = false;
		}

		config::census = config::census && s.name_to_string != nullptr && mod_list;
		config::strip_source_art = config::strip_source_art && s.texture_serialize != 0;
		config::share_identical_textures = config::share_identical_textures && s.texture_serialize != 0 && s.texture_init_rhi != 0 && s.create_texture2d != 0
			&& s.dynamic_rhi != nullptr && s.keep_texture_mip_data != nullptr && s.app_free != nullptr && s.crc_table != nullptr && s.finish_initial_load != 0 && mod_list;
		if (config::census && s.add_shader != 0 && s.serialize_shader_ref != 0 && __builtin_cpu_supports("sse4.2"))
		{
			create(s.add_shader, reinterpret_cast<void*>(&detour_add_shader), original::add_shader, "FShaderType::AddToShaderMaps");
			create(s.serialize_shader_ref, reinterpret_cast<void*>(&detour_serialize_shader_ref), original::serialize_shader_ref, "operator<<(FArchive&, FShader*&)");
		}
		if (config::census && s.load_shader_cache != 0 && s.find_material_map != 0 && s.serialize_material_map != 0 && s.merge_material_map != 0
			&& s.merge_add_shader != 0 && s.merge_add_mesh_shader != 0 && s.merge_add_mesh_map != 0)
		{
			create(s.find_material_map, reinterpret_cast<void*>(&detour_find_material_map), original::find_material_map, "FMaterialShaderMap::FindId");
			create(s.serialize_material_map, reinterpret_cast<void*>(&detour_serialize_material_map), original::serialize_material_map,
				"FMaterialShaderMap::Serialize");
			create(s.merge_material_map, reinterpret_cast<void*>(&detour_merge_material_map), original::merge_material_map, "FMaterialShaderMap::Merge");
			create(s.merge_add_shader, reinterpret_cast<void*>(&detour_merge_add_shader), original::merge_add_shader, "TShaderMap add (material)");
			create(s.merge_add_mesh_shader, reinterpret_cast<void*>(&detour_merge_add_mesh_shader), original::merge_add_mesh_shader,
				"TShaderMap add (vertex factory)");
			create(s.merge_add_mesh_map, reinterpret_cast<void*>(&detour_merge_add_mesh_map), original::merge_add_mesh_map, "vertex factory map copy");
		}
		config::stream_mod_textures = config::stream_mod_textures && s.load_bulk_data != 0 && s.queue_io_request != 0 && mod_list;
		config::load_mod_sounds_on_demand = config::load_mod_sounds_on_demand && s.load_bulk_data != 0 && mod_list;
		if (texstream::enable())
		{
			create(s.load_bulk_data, reinterpret_cast<void*>(&detour_load_bulk_data), original::load_bulk_data, "FUntypedBulkData::LoadDataIntoMemory");
			if (config::stream_mod_textures)
			{
				create(s.queue_io_request, reinterpret_cast<void*>(&detour_queue_io_request), original::queue_io_request, "FAsyncIOSystemBase::QueueIORequest");
				create(s.config_get_int, reinterpret_cast<void*>(&detour_config_get_int), original::config_get_int, "FConfigCacheIni::GetInt");
				create(s.texture_create_resource, reinterpret_cast<void*>(&detour_texture_create_resource), original::texture_create_resource,
					"UTexture2D::CreateResource");
			}
		}
		// A payload left in its package is only safe while these can serve it.
		config::stream_mod_textures = config::stream_mod_textures && original::load_bulk_data != nullptr && original::queue_io_request != nullptr;
		config::load_mod_sounds_on_demand = config::load_mod_sounds_on_demand && original::load_bulk_data != nullptr;
		if (config::census || config::strip_source_art || config::stream_mod_textures || config::load_mod_sounds_on_demand)
		{
			create(s.bulk_serialize, reinterpret_cast<void*>(&detour_bulk_serialize), original::bulk_serialize, "FUntypedBulkData::Serialize");
		}
		if (original::bulk_serialize == nullptr)
		{
			config::census = false;
			config::strip_source_art = false;
			config::stream_mod_textures = false;
			config::load_mod_sounds_on_demand = false;
		}
		if (config::strip_source_art || config::share_identical_textures)
		{
			create(s.texture_serialize, reinterpret_cast<void*>(&detour_texture_serialize), original::texture_serialize, "UTexture::Serialize");
		}
		if (original::texture_serialize == nullptr)
		{
			config::strip_source_art = false;
			config::share_identical_textures = false;
		}
		if (config::share_identical_textures)
		{
			texshare::enable(s.crc_table);
			create(s.texture_init_rhi, reinterpret_cast<void*>(&detour_texture_init_rhi), original::texture_init_rhi, "FTexture2DResource::InitRHI");
			create(s.create_texture2d, reinterpret_cast<void*>(&detour_create_texture2d), original::create_texture2d, "FD3D9DynamicRHI::CreateTexture2D");
		}
		if (config::limit_loading_screen_rate && s.tick_rendering_tickables != 0 && s.render_thread_idle != nullptr && s.tick_during_load != nullptr)
		{
			create(s.tick_rendering_tickables, reinterpret_cast<void*>(&detour_tick_rendering_tickables), original::tick_rendering_tickables, "TickRenderingTickables");
		}

		// The engine logs the conflict and keeps the first package either way; the modal box
		// only stalls startup until someone clicks it.
		if (config::suppress_ambiguous_package_dialog && s.ambiguous_package_msgf != 0
			&& sigscan::write_code(s.ambiguous_package_msgf, { 0x0F, 0x1F, 0x44, 0x00, 0x00 }))
		{
			logx::write("ambiguous package name dialog suppressed (still logged by the engine)");
		}
		if (config::spread_cube_captures && s.capture_scene_cube != 0
			&& create(s.capture_scene_cube, reinterpret_cast<void*>(&detour_capture_scene_cube), original::capture_scene_cube,
				"FSceneCaptureProbeCube::CaptureScene"))
		{
			cubecapture::install(s.capture_scene_cube);
		}
		if (config::stream_for_zoom && s.add_streaming_view != 0)
		{
			create(s.add_streaming_view, reinterpret_cast<void*>(&detour_add_streaming_view), original::add_streaming_view, "AddViewInformation");
		}
		if (config::clean_hud_masks && s.add_mask_region != 0 && s.draw_mask_region != 0 && hudmask::available()
			&& create(s.add_mask_region, reinterpret_cast<void*>(&detour_add_mask_region), original::add_mask_region, "FCanvas mask region"))
		{
			create(s.draw_mask_region, reinterpret_cast<void*>(&detour_draw_mask_region), original::draw_mask_region, "mask region drawing");
		}
		if (((fits_screen() && s.perspective_matrix != 0) || s.draw_distance_scale != 0 || config::dof_fix_focus)
			&& create(s.calc_scene_view, reinterpret_cast<void*>(&detour_calc_scene_view), original::calc_scene_view, "ULocalPlayer::CalcSceneView")
			&& config::widen_view && s.perspective_matrix != 0)
		{
			create(s.perspective_matrix, reinterpret_cast<void*>(&detour_perspective_matrix), original::perspective_matrix, "FPerspectiveMatrix constructor");
		}
		if (config::match_xinput_pads && s.xinput_name_lookup_return != 0
			&& create(s.find_setup_by_guid, reinterpret_cast<void*>(&detour_find_setup_by_guid), original::find_setup_by_guid, "controller setup by GUID"))
		{
			create(s.find_setup_by_name, reinterpret_cast<void*>(&detour_find_setup_by_name), original::find_setup_by_name, "controller setup by name");
		}
		if (config::prompts_from_start && s.poll_input != 0)
		{
			create(s.poll_input, reinterpret_cast<void*>(&detour_poll_input), original::poll_input, "UWindowsClient viewport input");
		}
		config::trace_mod_use = config::trace_mod_use && mod_list;
		if (config::trace_mod_use)
		{
			create(s.construct_object, reinterpret_cast<void*>(&detour_construct_object), original::construct_object, "StaticConstructObject");
			create(s.load_object, reinterpret_cast<void*>(&detour_load_object), original::load_object, "StaticLoadObject");
			create(s.create_import, reinterpret_cast<void*>(&detour_create_import), original::create_import, "ULinkerLoad::CreateImport");
			create(s.get_all_script_classes, reinterpret_cast<void*>(&detour_get_all_script_classes), original::get_all_script_classes, "GetAllScriptClasses");
		}
		if (((config::cache_virtual_call_lookups && s.virtual_call_lookup_returns[0] != 0 && s.objects != nullptr) || config::trace_mod_use)
			&& s.static_find_object != 0)
		{
			create(s.static_find_object, reinterpret_cast<void*>(&detour_static_find_object), original::static_find_object, "StaticFindObject");
		}
		if ((config::sample_startup || config::sample_map_loads || config::capture_key != 0) && s.process_internal != 0)
		{
			create(s.process_internal, reinterpret_cast<void*>(&detour_process_internal), original::process_internal, "UObject::ProcessInternal");
		}
		if (config::fast_script_sort && s.exec_sort != 0)
		{
			create(s.exec_sort, reinterpret_cast<void*>(&scriptsort::exec_sort), original::exec_sort, "UObject::execSort");
		}
		if (config::fast_mem_crc && s.mem_crc != 0 && s.crc_table != nullptr)
		{
			memcrc::set_table(s.crc_table);
			create(s.mem_crc, reinterpret_cast<void*>(&memcrc::compute), original::mem_crc, "appMemCrc");
		}
		if (config::skip_missing_localization)
		{
			create(s.config_find, reinterpret_cast<void*>(&detour_config_find), original::config_find, "FConfigCacheIni::Find");
			if (s.gsys != nullptr && s.localize != 0 && s.load_localized != 0)
			{
				create(s.localize, reinterpret_cast<void*>(&detour_localize), original::localize, "Localize");
				create(s.load_localized, reinterpret_cast<void*>(&detour_load_localized), original::load_localized, "LoadLocalized package");
			}
		}

		if (config::profile || config::census || config::track_allocations || config::allocator_collect || config::sample_startup || config::sample_map_loads
			|| config::share_identical_textures || config::limit_loading_screen_rate)
		{
			create(s.pre_init, reinterpret_cast<void*>(&detour_pre_init), original::pre_init, "FEngineLoop::PreInit");
			create(s.finish_initial_load, reinterpret_cast<void*>(&detour_finish_initial_load), original::finish_initial_load, "FinishInitialLoad");
			create(s.instance_all_mods, reinterpret_cast<void*>(&detour_instance_all_mods), original::instance_all_mods, "InstanceAllModsStatic");
			create(s.load_map, reinterpret_cast<void*>(&detour_load_map), original::load_map, "UGameEngine::LoadMap");
			create(s.collect_garbage, reinterpret_cast<void*>(&detour_collect_garbage), original::collect_garbage, "UObject::CollectGarbage");
		}
		if (s.level_reflects != 0)
		{
			create(s.level_reflects, reinterpret_cast<void*>(&detour_level_reflects), original::level_reflects, "level allows reflections");
		}
		const bool effects = s.update_viewport_device != 0 && s.render_base_pass != 0 && s.render_group_end != 0
			&& create(s.render_base_pass, reinterpret_cast<void*>(&detour_render_base_pass), original::render_base_pass, "FSceneRenderer::RenderDPGBasePass")
			&& create(s.render_group_end, reinterpret_cast<void*>(&detour_render_group_end), original::render_group_end, "FSceneRenderer::RenderDPGEnd");
		if (effects)
		{
			if (s.march_reflections != 0
				&& create(s.resolve_scene_color, reinterpret_cast<void*>(&detour_resolve_scene_color), original::resolve_scene_color, "scene color resolve")
				&& create(s.march_reflections, reinterpret_cast<void*>(&detour_march_reflections), original::march_reflections, "reflection ray march"))
			{
				reflections::install();
			}
			if (s.render_occlusion != 0
				&& create(s.render_occlusion, reinterpret_cast<void*>(&detour_render_occlusion), original::render_occlusion, "FAmbientOcclusionSceneProxy::Render"))
			{
				occlusion::install();
				if (s.create_occlusion_proxy != 0)
				{
					create(s.create_occlusion_proxy, reinterpret_cast<void*>(&detour_create_occlusion_proxy), original::create_occlusion_proxy,
						"UAmbientOcclusionEffect::CreateSceneProxy");
				}
			}
		}
		if (effects && s.render_sprites != 0 && s.construct_focus_proxy != 0 && s.largest_sprite != nullptr
			&& create(s.render_sprites, reinterpret_cast<void*>(&detour_render_sprites), original::render_sprites, "RenderBokehDOF"))
		{
			dof::install();
			create(s.construct_focus_proxy, reinterpret_cast<void*>(&detour_construct_focus_proxy), original::construct_focus_proxy,
				"FDOFAndBloomPostProcessSceneProxy constructor");
		}
		if (s.draw_distance_scale != 0
			&& create(s.draw_distance_scale, reinterpret_cast<void*>(&detour_draw_distance_scale), original::draw_distance_scale, "GetMaxDrawDistanceScale"))
		{
			create(s.cull_object, reinterpret_cast<void*>(&detour_cull_object), original::cull_object, "object draw distance check");
			if (s.set_instanced_mesh != 0)
			{
				create(s.set_instanced_mesh, reinterpret_cast<void*>(&detour_set_instanced_mesh), original::set_instanced_mesh, "instanced mesh parameters");
			}
		}
		if ((config::profile || effects) && s.update_viewport_device != 0)
		{
			create(s.update_viewport_device, reinterpret_cast<void*>(&detour_update_viewport_device), original::update_viewport_device, "D3D9 viewport device update");
		}
		if ((config::sample_startup || config::sample_map_loads || config::capture_key != 0) && s.render_thread_init != 0)
		{
			create(s.render_thread_init, reinterpret_cast<void*>(&detour_render_thread_init), original::render_thread_init, "FRenderingThread::Init");
		}

		const MH_STATUS applied = MH_ApplyQueued();
		if (applied != MH_OK)
		{
			logx::write("MH_ApplyQueued failed (%s)", MH_StatusToString(applied));
			return false;
		}
		logx::write("hooks installed");
		return true;
	}
}
