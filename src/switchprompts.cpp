#include "switchprompts.h"

#include "game.h"
#include "log.h"
#include "scriptcall.h"

#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <vector>

namespace switchprompts
{
	namespace
	{
		using ue3::object::field;
		using ue3::object::ref;

		struct Colour
		{
			float r, g, b, a;
		};

		// The artwork's colour stands for the action, not the button: the prompts the scripts
		// use for Interact are red, like its pointer, and the ones for Attack are blue.
		constexpr Colour interact_colour { 0.729919f, 0.0f, 0.006585f, 1.0f };
		constexpr Colour attack_colour { 0.0f, 0.126576f, 0.729919f, 1.0f };

		struct Prompt
		{
			const wchar_t* icon;
			const wchar_t* path;
			void* material;
			void* recoloured; // instance in the colour of the action that lacks this button
		};

		Prompt prompts[] = {
			{ L"SWITCH_A", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch", nullptr, nullptr },
			{ L"SWITCH_B", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch_b", nullptr, nullptr },
			{ L"SWITCH_X", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch_x", nullptr, nullptr },
			{ L"SWITCH_Y", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch_y", nullptr, nullptr },
			{ L"SWITCH_DPAD_LEFT", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch_dpad_left", nullptr, nullptr },
			{ L"SWITCH_DPAD_RIGHT", L"HatinTime_HUD_Cursor.Materials.cursor_interact_switch_dpad_right", nullptr, nullptr },
		};

		uint8_t* interact_function = nullptr; // Hat_HUDElementInteractCursor.GetCursorInteractMaterial
		uint8_t* attack_function = nullptr;   // Hat_HUDElementHomingAttack.GetSwitchButtonReplacement
		size_t interact_icon_offset = 0;      // CacheCursorGamepadInfo.IconName in the cursor element

		// A script function's parameter that a value is written to before calling it.
		struct Parameter
		{
			size_t offset;
			const void* value;
			size_t size;
		};

		struct
		{
			void* klass = nullptr; // MaterialInstanceConstant
			void* outer = nullptr; // the transient package
			uint8_t* set_parent = nullptr;
			uint8_t* set_vector = nullptr;
			size_t parent_offset = 0;
			size_t name_offset = 0;
			size_t value_offset = 0;
		} instances;

		Prompt* find_prompt(const ue3::FString& icon)
		{
			for (Prompt& prompt : prompts)
			{
				if (_wcsicmp(icon.c_str(), prompt.icon) == 0)
				{
					return &prompt;
				}
			}
			return nullptr;
		}

		std::vector<uint64_t> make_locals(const uint8_t* function)
		{
			return std::vector<uint64_t>((static_cast<size_t>(field<int32_t>(function, ue3::function::parms_size)) + 7) / 8 + 1);
		}

		void call(void* object, uint8_t* function, std::initializer_list<Parameter> parameters)
		{
			std::vector<uint64_t> parms = make_locals(function);
			for (const Parameter& p : parameters)
			{
				std::memcpy(reinterpret_cast<uint8_t*>(parms.data()) + p.offset, p.value, p.size);
			}
			game::sym.process_event(object, function, parms.data(), nullptr);
		}

		// Made on first use: rendering is not set up yet when the pad is found.
		void* recoloured(Prompt& prompt, const Colour& colour)
		{
			if (prompt.recoloured == nullptr)
			{
				void* instance = reinterpret_cast<game::ConstructObjectFn>(game::sym.construct_object)(
					instances.klass, instances.outer, 0, 0, nullptr, nullptr, nullptr, nullptr);
				if (instance == nullptr)
				{
					return prompt.material;
				}
				// Nothing the garbage collector follows refers to it.
				ref<uint64_t>(instance, ue3::object::flags) |= ue3::object::root_set;
				uint64_t name = 0;
				game::sym.name_ctor(&name, L"Color", 1);
				call(instance, instances.set_parent, { { instances.parent_offset, &prompt.material, sizeof(void*) } });
				call(instance, instances.set_vector, { { instances.name_offset, &name, sizeof(name) }, { instances.value_offset, &colour, sizeof(colour) } });
				prompt.recoloured = instance;
			}
			return prompt.recoloured;
		}

		void set_result(void* result, void* material)
		{
			if (result != nullptr)
			{
				*static_cast<void**>(result) = material;
			}
		}

		// function MaterialInterface GetCursorInteractMaterial()
		void exec_interact_prompt(void* object, uint8_t* frame, void* result)
		{
			scriptcall::finish_arguments(frame);
			std::vector<uint64_t> locals = make_locals(interact_function);
			void* material = nullptr;
			scriptcall::run(object, interact_function, reinterpret_cast<uint8_t*>(locals.data()), &material);
			Prompt* prompt = material == nullptr ? find_prompt(ref<ue3::FString>(object, interact_icon_offset)) : nullptr;
			set_result(result, prompt != nullptr ? recoloured(*prompt, interact_colour) : material);
		}

		// static function Surface GetSwitchButtonReplacement(string ButtonIconName)
		void exec_attack_prompt(void* object, uint8_t* frame, void* result)
		{
			std::vector<uint64_t> locals = make_locals(attack_function);
			auto* icon = reinterpret_cast<ue3::FString*>(locals.data());
			scriptcall::step(field<void*>(frame, ue3::frame::object), frame, icon);
			scriptcall::finish_arguments(frame);
			// Looked up first: run() frees the string with the other parameters.
			Prompt* const prompt = find_prompt(*icon);
			void* material = nullptr;
			scriptcall::run(object, attack_function, reinterpret_cast<uint8_t*>(locals.data()), &material);
			set_result(result, material == nullptr && prompt != nullptr ? recoloured(*prompt, attack_colour) : material);
		}

		uint8_t* find_object(const wchar_t* path)
		{
			// Everything derives from Object, so asking for that class matches any object.
			static void* object_class = nullptr;
			const ue3::TArray<void*>& objects = *game::sym.objects;
			for (int32_t i = 0; object_class == nullptr && i < objects.num; ++i)
			{
				if (objects.data[i] != nullptr)
				{
					object_class = field<void*>(objects.data[i], ue3::object::klass);
					while (void* super = field<void*>(object_class, ue3::object::super_struct))
					{
						object_class = super;
					}
				}
			}
			return static_cast<uint8_t*>(reinterpret_cast<game::StaticFindObjectFn>(game::sym.static_find_object)(object_class, 0, path, 0));
		}

		uint8_t* find_child(const uint8_t* parent, const wchar_t* name)
		{
			uint8_t* child = parent != nullptr ? field<uint8_t*>(parent, ue3::structure::children) : nullptr;
			while (child != nullptr && _wcsicmp(game::object_name(child).c_str(), name) != 0)
			{
				child = field<uint8_t*>(child, ue3::structure::field_next);
			}
			return child;
		}

		// A script function is bound to ProcessInternal, which also confirms the layout.
		bool replaceable(const uint8_t* function)
		{
			return function != nullptr && field<uintptr_t>(function, ue3::function::func) == game::sym.process_internal
				&& (field<uint32_t>(function, ue3::function::function_flags) & (ue3::function::flag_native | ue3::function::flag_defined)) == ue3::function::flag_defined;
		}

		// CallFunction only goes through Func for native functions.
		void replace(uint8_t* function, game::NativeFn native)
		{
			ref<game::NativeFn>(function, ue3::function::func) = native;
			ref<uint32_t>(function, ue3::function::function_flags) |= ue3::function::flag_native;
		}
	}

	void install()
	{
		const auto& s = game::sym;
		if (interact_function != nullptr || s.objects == nullptr || s.static_find_object == 0 || s.process_internal == 0 || s.natives == nullptr
			|| s.frame_vtable == nullptr || s.name_to_string == nullptr || s.process_event == nullptr || s.construct_object == 0 || s.name_ctor == nullptr)
		{
			return;
		}
		for (Prompt& prompt : prompts)
		{
			prompt.material = find_object(prompt.path);
			if (prompt.material == nullptr)
			{
				logx::write("switch prompts: %s not found; left alone", logx::narrow(prompt.path).c_str());
				return;
			}
		}
		const uint8_t* cursor = find_object(L"HatinTimeGameContent.Hat_HUDElementInteractCursor");
		uint8_t* interact = find_child(cursor, L"GetCursorInteractMaterial");
		const uint8_t* info = find_child(cursor, L"CacheCursorGamepadInfo");
		const uint8_t* icon = find_child(find_child(cursor, L"CacheCursorGamepadInformation"), L"IconName");
		uint8_t* attack = find_child(find_object(L"HatinTimeGameContent.Hat_HUDElementHomingAttack"), L"GetSwitchButtonReplacement");
		const uint8_t* instance_class = find_object(L"Engine.MaterialInstanceConstant");
		uint8_t* set_parent = find_child(instance_class, L"SetParent");
		uint8_t* set_vector = find_child(instance_class, L"SetVectorParameterValue");
		const uint8_t* new_parent = find_child(set_parent, L"NewParent");
		const uint8_t* parameter_name = find_child(set_vector, L"ParameterName");
		const uint8_t* value = find_child(set_vector, L"Value");
		void* transient = find_object(L"Transient");
		if (!replaceable(interact) || !replaceable(attack) || info == nullptr || icon == nullptr || new_parent == nullptr || parameter_name == nullptr
			|| value == nullptr || transient == nullptr)
		{
			logx::write("switch prompts: the HUD scripts are not as expected; left alone");
			return;
		}
		interact_icon_offset = static_cast<size_t>(field<int32_t>(info, ue3::property::offset)) + field<int32_t>(icon, ue3::property::offset);
		instances.klass = const_cast<uint8_t*>(instance_class);
		instances.outer = transient;
		instances.set_parent = set_parent;
		instances.set_vector = set_vector;
		instances.parent_offset = field<int32_t>(new_parent, ue3::property::offset);
		instances.name_offset = field<int32_t>(parameter_name, ue3::property::offset);
		instances.value_offset = field<int32_t>(value, ue3::property::offset);
		interact_function = interact;
		attack_function = attack;
		replace(interact, &exec_interact_prompt);
		replace(attack, &exec_attack_prompt);
		logx::write("switch prompts: every Switch button prompt available for Interact and Attack (icon name at +%zu)", interact_icon_offset);
	}
}
