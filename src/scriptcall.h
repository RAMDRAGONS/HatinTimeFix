#pragma once

#include "ue3.h"

#include <cstddef>
#include <cstdint>

// Calling UnrealScript functions and reading arguments inside a native one.
namespace scriptcall
{
	template <class Fn>
	Fn vfunc(const void* object, size_t slot)
	{
		return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[slot]);
	}

	inline const uint8_t*& code(uint8_t* frame)
	{
		return *reinterpret_cast<const uint8_t**>(frame + ue3::frame::code);
	}

	// Evaluates the next expression of `frame` into `out`.
	void step(void* object, uint8_t* frame, void* out);

	// Skips the end of the argument list a native function was called with.
	void finish_arguments(uint8_t* frame);

	// Runs `function` on `object`. `locals` holds the parameters followed by zeroed locals,
	// ue3::function::parms_size bytes, and is destroyed afterwards.
	void run(void* object, uint8_t* function, uint8_t* locals, void* result);
}
