#include "scriptcall.h"

#include "game.h"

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
