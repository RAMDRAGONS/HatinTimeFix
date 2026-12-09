#pragma once

#include "ue3.h"

#include <cstdint>

// UnrealScript's GetModList returns its own deep copy of every installed mod's info, and some
// mods call it every frame: about 20,000 allocations per call. Copies are prepared ahead of
// time on a worker thread from a private master copy; a call only has to check that the
// engine's list still equals the master, which is several times cheaper than copying it.
namespace scriptmodlist
{
	// Fills `out` with a prepared copy of LoadedGameMods, or returns false when none is
	// ready or the list changed, leaving the call to the engine. Takes the mod list lock.
	bool take(ue3::TArray<uint8_t>* out);

	void report();
}
