#include "scriptcall.h"

#include <cstring>
#include <cwchar>

namespace scriptcall
{
	namespace
	{
		using ue3::object::field;

#pragma pack(push, 4)
		struct Frame
		{
			const void* vtable;
			int32_t allow_suppression;
			int32_t suppress_event_tag;
			int32_t auto_emit_line_terminator;
			uint8_t* node;
			void* object;
			const uint8_t* code;
			uint8_t* locals;
			void* previous;
			void* out_parms;
		};
#pragma pack(pop)
		static_assert(offsetof(Frame, node) == ue3::frame::node && offsetof(Frame, code) == ue3::frame::code && sizeof(Frame) == 68);

		void destroy_value(uint8_t* property, void* dest)
		{
			using Fn = void (*)(uint8_t*, void*);
			vfunc<Fn>(property, ue3::property::destroy_value)(property, dest);
		}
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

	void step(void* object, uint8_t* frame, void* out)
	{
		const uint8_t opcode = *code(frame)++;
		game::sym.natives[opcode](object, frame, out);
	}

	void finish_arguments(uint8_t* frame)
	{
		++code(frame); // EX_EndFunctionParms
		if (*code(frame) == 0x41) // EX_DebugInfo
		{
			step(field<void*>(frame, ue3::frame::object), frame, nullptr);
		}
	}

	std::vector<uint64_t> make_locals(const uint8_t* function)
	{
		return std::vector<uint64_t>((static_cast<size_t>(field<int32_t>(function, ue3::function::parms_size)) + 7) / 8 + 1);
	}

	void read_arguments(const uint8_t* function, uint8_t* frame, uint8_t* locals)
	{
		constexpr uint8_t end_function_parms = 0x16;
		for (const uint8_t* p = field<const uint8_t*>(function, ue3::structure::children); p != nullptr && *code(frame) != end_function_parms;
			 p = field<const uint8_t*>(p, ue3::structure::field_next))
		{
			step(field<void*>(frame, ue3::frame::object), frame, locals + field<int32_t>(p, ue3::property::offset));
		}
		finish_arguments(frame);
	}

	bool replaceable(const uint8_t* function)
	{
		// A script function is bound to ProcessInternal, which also confirms the layout.
		return function != nullptr && field<uintptr_t>(function, ue3::function::func) == game::sym.process_internal
			&& (field<uint32_t>(function, ue3::function::function_flags) & (ue3::function::flag_native | ue3::function::flag_defined)) == ue3::function::flag_defined;
	}

	void replace(uint8_t* function, game::NativeFn native)
	{
		// CallFunction only goes through Func for native functions.
		ue3::object::ref<game::NativeFn>(function, ue3::function::func) = native;
		ue3::object::ref<uint32_t>(function, ue3::function::function_flags) |= ue3::function::flag_native;
	}

	void restore(uint8_t* function)
	{
		ue3::object::ref<uintptr_t>(function, ue3::function::func) = game::sym.process_internal;
		ue3::object::ref<uint32_t>(function, ue3::function::function_flags) &= ~ue3::function::flag_native;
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

	void run(void* object, uint8_t* function, uint8_t* locals, void* result)
	{
		Frame frame { game::sym.frame_vtable, 1, 0, 1, function, object,
			field<const uint8_t*>(function, ue3::function::script), locals, nullptr, nullptr };
		reinterpret_cast<game::ProcessInternalFn>(game::sym.process_internal)(object, reinterpret_cast<uint8_t*>(&frame), result);
		for (uint8_t* p = field<uint8_t*>(function, ue3::function::constructor_link); p != nullptr;
			 p = field<uint8_t*>(p, ue3::property::constructor_link_next))
		{
			destroy_value(p, locals + field<int32_t>(p, ue3::property::offset));
		}
	}
}
