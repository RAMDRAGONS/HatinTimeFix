#pragma once

#include <cstdint>

// UnrealScript's dynamic array Sort() is a bubble sort that copies both elements into the
// comparison delegate's parameters on every comparison. Mods sorting the mod list run it
// over hundreds of large structs, stalling the game for seconds. This replaces it with a
// merge sort that calls the delegate the same way and yields the same order.
namespace scriptsort
{
	// Replacement for UObject::execSort.
	void exec_sort(void* object, uint8_t* frame, void* result);

	void report();
}
