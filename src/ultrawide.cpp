#include "ultrawide.h"

#include "config.h"
#include "game.h"
#include "log.h"
#include "scriptcall.h"

#include <cstring>
#include <iterator>
#include <vector>

namespace ultrawide
{
	namespace
	{
		using scriptcall::find_child;
		using scriptcall::find_object;
		using ue3::object::field;
		using ue3::object::ref;

		constexpr float base_aspect = 16.0f / 9.0f;

		// A number in a script function that a size or position is worked out from.
		struct Constant
		{
			const wchar_t* klass;
			const wchar_t* function;
			float value;
			int count; // times the value is in the function, of which the first is meant
			const bool& enabled;
			// How much to add when the screen gets as much wider again as a 16:9 one. Zero for
			// numbers multiplied with the width, which shrink to make up for it.
			float shift = 0.0f;
			int32_t offset = -1; // of the number in the bytecode, once found
			float written = 0.0f;
			bool unexpected = false;
			float applied_widening = 1.0f;
			const void* applied_world = nullptr;
		};

		Constant constants[] = {
			// Split screen and full screen.
			{ L"HatinTimeGameContent.Hat_BubbleTalker", L"GetScale", 1.2f, 1, config::fit_dialogue },
			{ L"HatinTimeGameContent.Hat_BubbleTalker", L"GetScale", 0.9f, 1, config::fit_dialogue },
			{ L"HatinTimeGameContent.Hat_HUDElementSubtitles", L"Render", 0.00035f, 1, config::fit_dialogue },
			// Both use lerp(FMax(ClipX, ClipY) * 0.5, FMin(ClipX, ClipY), 0.5) as their unit.
			{ L"HatinTimeGameContent.Hat_HUDElementFancy", L"GetFancyElementScreenSpacePosition", 0.5f, 6, config::fit_hud },
			{ L"HatinTimeGameContent.Hat_HUDElementFancy", L"RenderSingleElement", 0.5f, 2, config::fit_hud },
			{ L"HatinTimeGameContent.Hat_HUDElementHomingAttack", L"Render", 0.05f, 1, config::fit_hud },
			// Alone and in co-op.
			{ L"HatinTimeGameContent.Hat_HUDElementHookPrompt", L"Render", 0.05f, 1, config::fit_hud },
			{ L"HatinTimeGameContent.Hat_HUDElementHookPrompt", L"Render", 0.08f, 1, config::fit_hud },
			{ L"HatinTimeGameContent.Hat_HUDElementHookPrompt_Missing", L"Render", 0.07f, 1, config::fit_hud },
			// The item picker stands at a multiple of the height, while the slot it points at is
			// a quarter of the width from the left.
			{ L"HatinTimeGameContent.Hat_HUDMenuLoadout_Swap", L"RenderSwapMenu", 1.633f, 1, config::fit_menus, 0.25f * base_aspect },
		};

		// A script function run with changed arguments.
		struct Replacement
		{
			const wchar_t* klass;
			const wchar_t* function;
			game::NativeFn native;
			uint8_t* original = nullptr;
		};

		enum { hourglass, popup, chapter_info };
		extern Replacement replacements[3];

		float screen_widening = 1.0f;
		float view_widening = 1.0f;

		struct
		{
			bool found = false;
			size_t player_actor = 0;
			size_t actor_world = 0;
			size_t director_track = 0;
			size_t cinematic_mode = 0;
			uint32_t cinematic_mode_mask = 0;
			size_t hud_canvas = 0;
			size_t canvas_clip_x = 0;
			size_t canvas_clip_y = 0;
		} offsets;

		// Parameters of the functions in `replacements`, and struct members in them.
		struct
		{
			bool found = false;
			size_t hourglass_scale = 0;
			size_t hourglass_x = 0;
			size_t popup_x = 0;
			size_t popup_width = 0;
			size_t popup_height = 0;
			size_t popup_target_x = 0;
			size_t chapter_info_scale = 0;
		} parameters;

		bool find_offsets()
		{
			if (offsets.found)
			{
				return true;
			}
			const uint8_t* controller = find_object(L"Engine.PlayerController");
			const uint8_t* actor = find_child(find_object(L"Engine.Player"), L"Actor");
			const uint8_t* world = find_child(find_object(L"Engine.Actor"), L"WorldInfo");
			const uint8_t* track = find_child(controller, L"ControllingDirTrackInst");
			const uint8_t* cinematic = find_child(controller, L"bCinematicMode");
			const uint8_t* canvas = find_child(find_object(L"Engine.HUD"), L"Canvas");
			const uint8_t* clip_x = find_child(find_object(L"Engine.Canvas"), L"ClipX");
			const uint8_t* clip_y = find_child(find_object(L"Engine.Canvas"), L"ClipY");
			if (actor == nullptr || world == nullptr || track == nullptr || cinematic == nullptr || canvas == nullptr || clip_x == nullptr
				|| clip_y == nullptr)
			{
				return false;
			}
			offsets.player_actor = field<int32_t>(actor, ue3::property::offset);
			offsets.actor_world = field<int32_t>(world, ue3::property::offset);
			offsets.director_track = field<int32_t>(track, ue3::property::offset);
			offsets.cinematic_mode = field<int32_t>(cinematic, ue3::property::offset);
			offsets.cinematic_mode_mask = field<uint32_t>(cinematic, ue3::property::bool_mask);
			offsets.hud_canvas = field<int32_t>(canvas, ue3::property::offset);
			offsets.canvas_clip_x = field<int32_t>(clip_x, ue3::property::offset);
			offsets.canvas_clip_y = field<int32_t>(clip_y, ue3::property::offset);
			offsets.found = true;
			return true;
		}

		constexpr uint8_t float_const = 0x1E; // EX_FloatConst

		bool is_float(const uint8_t* script, int32_t offset, float value)
		{
			return script[offset - 1] == float_const && std::memcmp(script + offset, &value, sizeof(value)) == 0;
		}

		void report_unexpected(const wchar_t* klass, const wchar_t* function)
		{
			logx::write("ultrawide: %s.%s is not as expected; left alone", logx::narrow(klass).c_str(), logx::narrow(function).c_str());
		}

		void find_constant(Constant& constant, const uint8_t* function)
		{
			const auto* script = field<const uint8_t*>(function, ue3::function::script);
			const int32_t size = field<int32_t>(function, ue3::function::script_size);
			int count = 0;
			for (int32_t offset = 1; offset + static_cast<int32_t>(sizeof(float)) <= size; ++offset)
			{
				if (is_float(script, offset, constant.value) && ++count == 1)
				{
					constant.offset = offset;
				}
			}
			constant.unexpected = count != constant.count;
			constant.written = constant.value;
		}

		void write_constant(Constant& constant, uint8_t* function, float widening)
		{
			auto* script = field<uint8_t*>(function, ue3::function::script);
			if (constant.offset + static_cast<int32_t>(sizeof(float)) > field<int32_t>(function, ue3::function::script_size)
				|| (!is_float(script, constant.offset, constant.value) && !is_float(script, constant.offset, constant.written)))
			{
				constant.unexpected = true;
				return;
			}
			const float value = constant.shift != 0.0f ? constant.value + constant.shift * (widening - 1.0f) : constant.value / widening;
			std::memcpy(script + constant.offset, &value, sizeof(value));
			constant.written = value;
		}

		void apply_constants(float widening, const void* world)
		{
			uint8_t* functions[std::size(constants)] {};
			// Every number has to be found before the first one changes: a changed one can equal
			// another one of the same function.
			for (size_t i = 0; i < std::size(constants); ++i)
			{
				Constant& constant = constants[i];
				// Another map can mean the scripts were loaded again, with their original numbers.
				if (!constant.enabled || constant.unexpected
					|| (constant.applied_widening == widening && (constant.applied_world == world || widening == 1.0f)))
				{
					continue;
				}
				// The game loads many of these classes when they are first used.
				functions[i] = find_child(find_object(constant.klass), constant.function);
				if (functions[i] != nullptr && constant.offset < 0)
				{
					find_constant(constant, functions[i]);
					if (constant.unexpected)
					{
						report_unexpected(constant.klass, constant.function);
					}
				}
			}
			for (size_t i = 0; i < std::size(constants); ++i)
			{
				Constant& constant = constants[i];
				if (functions[i] == nullptr || constant.unexpected)
				{
					continue;
				}
				write_constant(constant, functions[i], widening);
				if (constant.unexpected)
				{
					report_unexpected(constant.klass, constant.function);
					continue;
				}
				if (constant.applied_widening != widening)
				{
					logx::write("ultrawide: %s.%s: %g is now %g", logx::narrow(constant.klass).c_str(), logx::narrow(constant.function).c_str(), constant.value, constant.written);
				}
				constant.applied_widening = widening;
				constant.applied_world = world;
			}
		}

		float to_middle(float x, float middle)
		{
			return middle + (x - middle) / view_widening;
		}

		// The act select screen draws over a planet in the world behind it and places everything
		// by the width of the screen, which only fits while the view does too.

		// function RenderHourglass(HUD H, float maxscale, MenuSelectHourglass MyGlass, optional ActSelectPass CurrentPass)
		void exec_hourglass(void* object, uint8_t* frame, void* result)
		{
			uint8_t* const function = replacements[hourglass].original;
			std::vector<uint64_t> locals = scriptcall::make_locals(function);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(function, frame, parms);
			ref<float>(parms, parameters.hourglass_scale) /= view_widening;
			float& x = ref<float>(parms, parameters.hourglass_x);
			x = to_middle(x, 0.5f);
			scriptcall::run(object, function, parms, result);
		}

		// static function Render(HUD H, Hat_HUDElement Parent, float PosX, float PosY, float sizeX, float sizeY, ActSelectPopupInfo PopUp)
		void exec_popup(void* object, uint8_t* frame, void* result)
		{
			uint8_t* const function = replacements[popup].original;
			std::vector<uint64_t> locals = scriptcall::make_locals(function);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(function, frame, parms);
			const auto* hud = field<const uint8_t*>(parms, 0);
			const auto* canvas = hud != nullptr ? field<const uint8_t*>(hud, offsets.hud_canvas) : nullptr;
			if (canvas != nullptr)
			{
				const float middle = field<float>(canvas, offsets.canvas_clip_x) / 2.0f;
				float& x = ref<float>(parms, parameters.popup_x);
				x = to_middle(x, middle);
				float& target_x = ref<float>(parms, parameters.popup_target_x);
				target_x = to_middle(target_x, middle);
				ref<float>(parms, parameters.popup_width) /= view_widening;
				ref<float>(parms, parameters.popup_height) /= view_widening;
			}
			scriptcall::run(object, function, parms, result);
		}

		// function RenderChapterInfo(HUD H, float minscale)
		void exec_chapter_info(void* object, uint8_t* frame, void* result)
		{
			uint8_t* const function = replacements[chapter_info].original;
			std::vector<uint64_t> locals = scriptcall::make_locals(function);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(function, frame, parms);
			ref<float>(parms, parameters.chapter_info_scale) /= view_widening;
			scriptcall::run(object, function, parms, result);
		}

		Replacement replacements[3] = {
			{ L"HatinTimeGameContent.Hat_HUDMenuActSelect", L"RenderHourglass", &exec_hourglass },
			{ L"HatinTimeGameContent.Hat_HUDMenuActSelect_Popup", L"Render", &exec_popup },
			{ L"HatinTimeGameContent.Hat_HUDMenuActSelect", L"RenderChapterInfo", &exec_chapter_info },
		};

		bool find_parameters(uint8_t* const (&functions)[std::size(replacements)])
		{
			const uint8_t* menu = find_object(replacements[hourglass].klass);
			const uint8_t* glass = find_child(functions[hourglass], L"MyGlass");
			const uint8_t* info = find_child(functions[popup], L"PopUp");
			bool found = true;
			const auto offset = [&found](const uint8_t* parent, const wchar_t* name) -> size_t
			{
				const uint8_t* property = find_child(parent, name);
				found = found && property != nullptr;
				return property != nullptr ? field<int32_t>(property, ue3::property::offset) : 0;
			};
			if (glass == nullptr || info == nullptr || offset(functions[popup], L"H") != 0)
			{
				return false;
			}
			parameters.hourglass_scale = offset(functions[hourglass], L"maxscale");
			parameters.hourglass_x = field<int32_t>(glass, ue3::property::offset) + offset(find_child(menu, L"MenuSelectHourglass"), L"PosX");
			parameters.popup_x = offset(functions[popup], L"PosX");
			parameters.popup_width = offset(functions[popup], L"sizeX");
			parameters.popup_height = offset(functions[popup], L"sizeY");
			parameters.popup_target_x = field<int32_t>(info, ue3::property::offset) + offset(find_child(menu, L"ActSelectPopupInfo"), L"TargetPosition");
			parameters.chapter_info_scale = offset(functions[chapter_info], L"minscale");
			parameters.found = found;
			return found;
		}

		void apply_replacements(const void* world)
		{
			static const void* applied_world = nullptr;
			static bool unexpected = false;
			if (!config::fit_menus || !config::widen_view || unexpected || applied_world == world || game::sym.process_internal == 0
				|| game::sym.natives == nullptr || game::sym.frame_vtable == nullptr)
			{
				return;
			}
			uint8_t* functions[std::size(replacements)] {};
			bool ours[std::size(replacements)] {};
			bool all_ours = true;
			for (size_t i = 0; i < std::size(replacements); ++i)
			{
				const Replacement& replacement = replacements[i];
				functions[i] = find_child(find_object(replacement.klass), replacement.function);
				if (functions[i] == nullptr)
				{
					return;
				}
				ours[i] = field<game::NativeFn>(functions[i], ue3::function::func) == replacement.native;
				all_ours = all_ours && ours[i];
			}
			applied_world = world;
			if (all_ours)
			{
				return;
			}
			for (size_t i = 0; i < std::size(replacements); ++i)
			{
				unexpected = unexpected || (!ours[i] && !scriptcall::replaceable(functions[i]));
			}
			if (unexpected || !find_parameters(functions))
			{
				unexpected = true;
				report_unexpected(replacements[hourglass].klass, replacements[hourglass].function);
				return;
			}
			for (size_t i = 0; i < std::size(replacements); ++i)
			{
				if (!ours[i])
				{
					replacements[i].original = functions[i];
					scriptcall::replace(functions[i], replacements[i].native);
				}
			}
			logx::write("ultrawide: act select screen follows the view");
		}

		// The mod level menu places nearly everything as on a 16:9 screen that starts at the left
		// edge, and a few things by the middle of the real one.
		struct
		{
			uint8_t* render = nullptr;         // Hat_HUDMenu_ModLevelSelect.Render
			uint8_t* mouse_position = nullptr; // Hat_HUDElement.GetMousePos
			uint8_t* push_translation = nullptr;
			uint8_t* pop_transform = nullptr;
			uint8_t* pages[3] {}; // of the menu being drawn
			float shift = 0.0f;   // of the page being drawn
		} mod_menu;

		constexpr const wchar_t* mod_menu_class = L"HatinTimeGameContent.Hat_HUDMenu_ModLevelSelect";
		constexpr const wchar_t* mod_menu_pages[] = { L"RenderGameModTileList", L"RenderPreview", L"RenderPreviewDLC" };

		// function Vector2D GetMousePos(HUD H)
		void exec_mouse_position(void* object, uint8_t* frame, void* result)
		{
			std::vector<uint64_t> locals = scriptcall::make_locals(mod_menu.mouse_position);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(mod_menu.mouse_position, frame, parms);
			float position[2] {};
			scriptcall::run(object, mod_menu.mouse_position, parms, position);
			position[0] -= mod_menu.shift;
			if (result != nullptr)
			{
				std::memcpy(result, position, sizeof(position));
			}
		}

		// function RenderGameModTileList(HUD H, float scale, float alpha), and the others alike
		template <size_t Page>
		void exec_mod_menu_page(void* object, uint8_t* frame, void* result)
		{
			uint8_t* const function = mod_menu.pages[Page];
			std::vector<uint64_t> locals = scriptcall::make_locals(function);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(function, frame, parms);
			auto* hud = field<uint8_t*>(parms, 0);
			auto* canvas = hud != nullptr ? field<uint8_t*>(hud, offsets.hud_canvas) : nullptr;
			const float width = canvas != nullptr ? field<float>(canvas, offsets.canvas_clip_x) : 0.0f;
			const float base_width = canvas != nullptr ? field<float>(canvas, offsets.canvas_clip_y) * base_aspect : 0.0f;
			if (width - base_width < 2.0f || mod_menu.shift != 0.0f)
			{
				scriptcall::run(object, function, parms, result);
				return;
			}
			mod_menu.shift = (width - base_width) / 2.0f;
			const float translation[3] = { mod_menu.shift, 0.0f, 0.0f };
			scriptcall::call(canvas, mod_menu.push_translation, { { 0, translation, sizeof(translation) } });
			ref<float>(canvas, offsets.canvas_clip_x) = base_width;
			scriptcall::replace(mod_menu.mouse_position, &exec_mouse_position);
			scriptcall::run(object, function, parms, result);
			scriptcall::restore(mod_menu.mouse_position);
			ref<float>(canvas, offsets.canvas_clip_x) = width;
			scriptcall::call(canvas, mod_menu.pop_transform, {});
			mod_menu.shift = 0.0f;
		}

		constexpr game::NativeFn mod_menu_natives[] = { &exec_mod_menu_page<0>, &exec_mod_menu_page<1>, &exec_mod_menu_page<2> };

		// function bool Render(HUD H)
		void exec_mod_menu(void* object, uint8_t* frame, void* result)
		{
			std::vector<uint64_t> locals = scriptcall::make_locals(mod_menu.render);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			scriptcall::read_arguments(mod_menu.render, frame, parms);
			// Mods extend this menu with pages of their own, so the ones to move are only known
			// here. The background Render draws itself has to keep covering the whole screen.
			bool replaced[std::size(mod_menu_pages)] {};
			for (size_t i = 0; i < std::size(mod_menu_pages); ++i)
			{
				uint8_t* page = nullptr;
				for (const auto* klass = field<const uint8_t*>(object, ue3::object::klass); klass != nullptr && page == nullptr;
					 klass = field<const uint8_t*>(klass, ue3::object::super_struct))
				{
					page = find_child(klass, mod_menu_pages[i]);
				}
				replaced[i] = scriptcall::replaceable(page);
				if (replaced[i])
				{
					mod_menu.pages[i] = page;
					scriptcall::replace(page, mod_menu_natives[i]);
				}
			}
			scriptcall::run(object, mod_menu.render, parms, result);
			for (size_t i = 0; i < std::size(mod_menu_pages); ++i)
			{
				if (replaced[i])
				{
					scriptcall::restore(mod_menu.pages[i]);
				}
			}
		}

		void apply_mod_menu(const void* world)
		{
			static const void* applied_world = nullptr;
			static bool unexpected = false;
			if (!config::fit_menus || unexpected || applied_world == world || game::sym.process_internal == 0 || game::sym.process_event == nullptr
				|| game::sym.natives == nullptr || game::sym.frame_vtable == nullptr)
			{
				return;
			}
			const uint8_t* menu = find_object(mod_menu_class);
			if (menu == nullptr)
			{
				return;
			}
			applied_world = world;
			uint8_t* render = find_child(menu, L"Render");
			uint8_t* mouse_position = find_child(find_object(L"HatinTimeGameContent.Hat_HUDElement"), L"GetMousePos");
			const uint8_t* canvas = find_object(L"Engine.Canvas");
			uint8_t* push_translation = find_child(canvas, L"PushTranslationMatrix");
			uint8_t* pop_transform = find_child(canvas, L"PopTransform");
			const bool ours = render != nullptr && field<game::NativeFn>(render, ue3::function::func) == &exec_mod_menu;
			if ((!ours && !scriptcall::replaceable(render)) || !scriptcall::replaceable(mouse_position) || push_translation == nullptr || pop_transform == nullptr)
			{
				unexpected = true;
				report_unexpected(mod_menu_class, L"Render");
				return;
			}
			mod_menu.mouse_position = mouse_position;
			mod_menu.push_translation = push_translation;
			mod_menu.pop_transform = pop_transform;
			if (!ours)
			{
				mod_menu.render = render;
				scriptcall::replace(render, &exec_mod_menu);
				logx::write("ultrawide: mod level menu is centred");
			}
		}
	}

	float begin_view(const uint8_t* player, void* viewport)
	{
		const auto& s = game::sym;
		if (s.objects == nullptr || s.static_find_object == 0 || s.name_to_string == nullptr || !find_offsets())
		{
			return 1.0f;
		}
		const auto* controller = field<const uint8_t*>(player, offsets.player_actor);
		if (controller == nullptr)
		{
			return 1.0f;
		}
		using GetSizeFn = uint32_t (*)(void*);
		const uint32_t width = scriptcall::vfunc<GetSizeFn>(viewport, 2)(viewport);
		const uint32_t height = scriptcall::vfunc<GetSizeFn>(viewport, 3)(viewport);
		if (width == 0 || height == 0)
		{
			return 1.0f;
		}
		// The whole screen, so that split screen keeps the proportions it has at 16:9.
		float widening = static_cast<float>(width) / static_cast<float>(height) / base_aspect;
		if (widening < 1.01f) // 1366x768 and the like are not exactly 16:9
		{
			widening = 1.0f;
		}
		if (widening != screen_widening)
		{
			logx::write("ultrawide: screen is %.2f times as wide as 16:9", widening);
			screen_widening = widening;
		}
		const auto* world = field<const void*>(controller, offsets.actor_world);
		apply_constants(widening, world);
		if (widening != 1.0f)
		{
			apply_replacements(world);
			apply_mod_menu(world);
		}

		const bool cutscene = field<const void*>(controller, offsets.director_track) != nullptr
			|| (field<uint32_t>(controller, offsets.cinematic_mode) & offsets.cinematic_mode_mask) != 0;
		view_widening = !config::widen_view || (cutscene && !config::widen_cutscenes) ? 1.0f : widening;
		return view_widening;
	}
}
