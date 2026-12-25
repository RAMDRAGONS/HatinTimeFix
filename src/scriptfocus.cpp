#include "scriptfocus.h"

#include "config.h"
#include "game.h"
#include "log.h"
#include "scriptcall.h"

#include <windows.h>

#include <iterator>
#include <vector>

namespace scriptfocus
{
	namespace
	{
		using scriptcall::find_child;
		using scriptcall::find_object;
		using ue3::object::field;
		using ue3::object::ref;

		constexpr const wchar_t* function_name = L"GetCinematicPostProcessSettings";
		constexpr float default_radius = 180.0f;
		constexpr uint8_t ex_empty_parm_value = 0x4A;

		struct Camera
		{
			const wchar_t* klass;
			game::NativeFn native;
			uint8_t* function = nullptr;
			size_t radius = 0;   // the parameter
			size_t distance = 0; // DOF_FocusDistance in the result
			bool unexpected = false;
			bool reported = false;
		};
		extern Camera cameras[3];

		// function PostProcessSettings GetCinematicPostProcessSettings(optional float dofradius = 180)
		template <size_t Index>
		void exec_settings(void* object, uint8_t* frame, void* result)
		{
			const Camera& camera = cameras[Index];
			std::vector<uint64_t> locals = scriptcall::make_locals(camera.function);
			auto* parms = reinterpret_cast<uint8_t*>(locals.data());
			const bool given = *scriptcall::code(frame) != ex_empty_parm_value;
			scriptcall::read_arguments(camera.function, frame, parms);
			float& radius = ref<float>(parms, camera.radius);
			if (!given)
			{
				radius = default_radius;
			}
			const float camera_distance = radius;
			scriptcall::run(object, camera.function, parms, result);
			// Without a radius the caller sets the focus itself.
			if (config::dof_fix_focus && given && result != nullptr)
			{
				ref<float>(result, camera.distance) = camera_distance;
			}
		}

		Camera cameras[3] = {
			{ L"HatinTimeGameContent.Hat_HUDMenuShop", &exec_settings<0> },
			{ L"HatinTimeGameContent.Hat_DecorationStand", &exec_settings<1> },
			{ L"VanessaCurseMod.Tag_HudMenu_CrownShop", &exec_settings<2> },
		};

		void take_over(Camera& camera)
		{
			uint8_t* function = find_child(find_object(camera.klass), function_name);
			if (function == nullptr || field<game::NativeFn>(function, ue3::function::func) == camera.native)
			{
				return;
			}
			const uint8_t* radius = find_child(function, L"dofradius");
			const uint8_t* distance = find_child(find_child(find_object(L"Engine.PostProcessVolume"), L"PostProcessSettings"), L"DOF_FocusDistance");
			const uint8_t* result = find_child(function, L"ReturnValue");
			// Mods can declare these differently, and the distance is written into the result.
			if (!scriptcall::replaceable(function) || radius == nullptr || field<const uint8_t*>(function, ue3::structure::children) != radius
				|| field<int32_t>(radius, ue3::property::element_size) != sizeof(float) || distance == nullptr || result == nullptr
				|| field<int32_t>(result, ue3::property::element_size) < field<int32_t>(distance, ue3::property::offset) + static_cast<int32_t>(sizeof(float)))
			{
				camera.unexpected = true;
				logx::write("camera focus: %s.%s is not as expected; left alone", logx::narrow(camera.klass).c_str(), logx::narrow(function_name).c_str());
				return;
			}
			camera.function = function;
			camera.radius = field<int32_t>(radius, ue3::property::offset);
			camera.distance = field<int32_t>(distance, ue3::property::offset);
			scriptcall::replace(function, camera.native);
			if (!camera.reported)
			{
				camera.reported = true;
				logx::write("camera focus: %s focuses on what it shows", logx::narrow(camera.klass).c_str());
			}
		}
	}

	void update()
	{
		const auto& s = game::sym;
		if (s.objects == nullptr || s.static_find_object == 0 || s.process_internal == 0 || s.natives == nullptr || s.frame_vtable == nullptr
			|| s.name_to_string == nullptr)
		{
			return;
		}
		// Scripts can be loaded again with another map, with their original functions.
		static ULONGLONG checked = 0;
		const ULONGLONG now = GetTickCount64();
		if (now - checked < 1000)
		{
			return;
		}
		checked = now;
		for (Camera& camera : cameras)
		{
			if (!camera.unexpected)
			{
				take_over(camera);
			}
		}
	}
}
