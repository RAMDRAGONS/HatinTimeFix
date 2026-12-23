#pragma once

#include "game.h"
#include "ue3.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

// Finding UnrealScript objects, calling script functions and reading arguments inside a
// native one.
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

	// The loaded object of any class with this full name ("Package.Object"), or null.
	uint8_t* find_object(const wchar_t* path);

	// A function, property or struct declared directly in `parent`, or null.
	uint8_t* find_child(const uint8_t* parent, const wchar_t* name);

	// Evaluates the next expression of `frame` into `out`.
	void step(void* object, uint8_t* frame, void* out);

	// Skips the end of the argument list a native function was called with.
	void finish_arguments(uint8_t* frame);

	// Zeroed parameters and locals for one call of `function`.
	std::vector<uint64_t> make_locals(const uint8_t* function);

	// Evaluates the arguments a native replacement of `function` was called with into
	// `locals`. Not for functions with out parameters.
	void read_arguments(const uint8_t* function, uint8_t* frame, uint8_t* locals);

	// Whether `function` is an ordinary script function that replace() can take over.
	bool replaceable(const uint8_t* function);

	// Makes script calls of `function` run `native`. run() still runs the original.
	void replace(uint8_t* function, game::NativeFn native);

	// Undoes replace().
	void restore(uint8_t* function);

	// A parameter that a value is written to before a call.
	struct Parameter
	{
		size_t offset;
		const void* value;
		size_t size;
	};

	// Calls a script or native `function` on `object` as the engine does.
	void call(void* object, uint8_t* function, std::initializer_list<Parameter> parameters);

	// Runs `function` on `object`. `locals` holds the parameters followed by zeroed locals,
	// ue3::function::parms_size bytes, and is destroyed afterwards.
	void run(void* object, uint8_t* function, uint8_t* locals, void* result);
}
