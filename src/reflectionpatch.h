#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Rewrites a compiled ps_3_0 material shader so that its world cube map lookups are mixed
// with last frame's screen-space reflections, and its reflection vector, roughness and depth
// go to a second render target for the next ray march.
namespace reflectionpatch
{
	// Pixel shader constants the added code reads. The game's shaders stay below them.
	constexpr uint32_t first_constant = 216;
	enum Constant : uint32_t
	{
		constant_numbers,   // 0, -1, 0.1, 0.8
		constant_fade,      // -1 / roughness limit, 1, smallest cube map brightness, opacity
		constant_surface,   // 0, 0, 0, a mip level above any real one
		constant_history_u, // previous translated world to history texture u * w
		constant_history_v,
		constant_history_w,
		constant_depth,     // translated world to view depth
		constant_count,
	};

	// Reflections fade out towards this roughness; beyond it surfaces only use the cube map.
	constexpr float roughness_limit = 0.45f;

	enum class Result
	{
		patched,
		no_cube_map,   // no world cube map, or only lookups too blurry for reflections
		no_position,   // no interpolated world position to reproject with
		no_registers,  // no free sampler, temporary or constant
		unsupported,   // not ps_3_0, malformed, or a lookup of an unknown shape
	};

	struct Patched
	{
		std::vector<uint32_t> code;
		uint32_t sampler = 0; // the history texture's
		bool writes_surface = false;
	};

	Result patch(const uint32_t* code, size_t words, Patched& out);
}
