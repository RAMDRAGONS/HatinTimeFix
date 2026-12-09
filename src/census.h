#pragma once

#include <cstdint>

// Accounts for every bulk data payload (texture mips, sound data) that mod startup packages
// load, and reports how much of it is still held in RAM.
namespace census
{
	// Runs after FUntypedBulkData::Serialize; records payloads whose owner lives in a mod
	// startup package.
	void on_bulk_serialized(uint8_t* bulk, uint8_t* archive, void* owner);

	// After FShaderType::AddToShaderMaps, for every shader a shader cache loads.
	void on_shader_added(const uint8_t* shader);

	// A shader map's reference to a shader, read while loading.
	void on_shader_ref();

	// A material shader map a shader cache deserialized; `registered` when an equivalent map
	// was already registered, so the engine merges this one into it and discards it.
	void on_material_map_loaded(bool registered, double seconds);

	// One such merge, with the shaders and per-vertex-factory maps it added.
	void on_material_map_merged(uint64_t shaders_added, uint64_t mesh_maps_added);

	// Logs the current state. Must run on the game thread.
	void report(const char* label);

	// report() at most once per interval, for hooks that fire often.
	void maybe_report(const char* label, double min_interval_seconds);
}
