#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Rewrites compiled ps_3_0 shaders of the game for its screen-space reflections.
namespace reflectionpatch
{
	// Pixel shader constants the added code reads. The game's shaders stay below them.
	constexpr uint32_t first_constant = 216;
	enum Constant : uint32_t
	{
		constant_numbers,   // 0, -1, 0.1, 0.8
		constant_fade,      // -1 / roughness limit, 1, smallest cube map brightness, opacity
		constant_surface,   // 0, 0, 0, a mip level above any real one
		constant_history_u, // translated world to history texture u * w
		constant_history_v,
		constant_history_w,
		constant_depth,     // translated world to view depth
		constant_screen,    // xy, zw: scale and bias from pixels to history texture coordinates
		constant_count,

		// Instead, for the shaders that draw normals:
		constant_view_pixel = constant_history_u, // xy, zw: scale and bias from pixels to view space at a depth of 1
		constant_view_x = constant_history_v,     // xyz: world to view space, w: 0.5
		constant_view_y = constant_history_w,
		constant_view_z = constant_depth,         // w: a tiny step towards the camera
	};

	// Reflections fade out towards this roughness; beyond it surfaces only use the cube map.
	constexpr float roughness_limit = 0.45f;

	enum class Result
	{
		patched,
		already_reflects, // compiled for them
		no_cube_map,   // no world cube map, or only lookups too blurry for reflections
		no_position,   // its interpolated world position is declared in an unknown way
		no_registers,  // no free sampler, temporary or constant
		unsupported,   // not ps_3_0, malformed, or a lookup of an unknown shape
	};

	struct Patched
	{
		std::vector<uint32_t> code;
		uint32_t sampler = 0; // the history texture's
		bool writes_surface = false;
		// No world position to reproject with: takes the history from the same pixel, and writes
		// a depth of 0.
		bool from_same_pixel = false;
		std::vector<uint32_t> surface_code; // draws the surface alone, to the first target; empty without one
		std::vector<uint32_t> normal_code;  // the same as the game's normals for its reflections
	};

	// Mixes the reflections into the world cube map lookups of a material, and writes its
	// reflection vector, roughness and depth to a second render target.
	Result patch(const uint32_t* code, size_t words, Patched& out);

	struct Tuning
	{
		uint32_t steps = 0; // per ray, up to 255; 0 keeps the shader's own
		bool one_ray = false; // instead of two on rough surfaces
		bool skip_unneeded = false; // pixels that reflect nothing, and steps after a hit
		bool skip_empty = false;    // steps in front of everything around them
		bool vary_steps = false;    // moves the steps by up to one, differently in every pixel
		bool pass_behind = false;   // goes on after passing behind something, instead of missing
		bool sharp_contacts = false; // blurs less close to the reflecting surface, if it blurs at all

		bool operator==(const Tuning&) const = default;
	};

	// The game's ray march, in any of its quality levels.
	bool is_march(const uint32_t* code, size_t words);

	// Where the greatest 1 / depth of tiles is looked up: mip level 0 has tiles of 8 pixels, and
	// each further one doubles them.
	constexpr uint32_t first_tile_level = 3;
	constexpr uint32_t tile_levels = 7;
	enum MarchConstant : uint32_t
	{
		march_tiles = first_constant, // xy: texture coordinates to those of the tiles, zw: a pixel of the scene
		march_constant_end,
	};

	struct March
	{
		std::vector<uint32_t> code;
		int32_t tile_sampler = -1; // -1: none
		bool scatters = false; // its rays, over rough surfaces
	};

	// False if the shader does not look as expected.
	bool tune_march(const uint32_t* code, size_t words, const Tuning& tuning, March& out);
}
