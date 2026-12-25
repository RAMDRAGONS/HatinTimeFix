#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3DDevice9;

// Extends the game's screen-space reflections. Its materials have to be compiled for them, so
// the shaders of all other shiny ones are rewritten the first time they draw: they sample the
// game's reflections, and record their surfaces for its ray march. The ray march itself is
// adjusted the same way. Rendering thread only.
namespace reflections
{
	// Compiles the passes in the background.
	void install();

	// Around the game's (re)creation of its Direct3D device.
	void before_device_update(uint8_t* rhi);
	void after_device_update(uint8_t* rhi);

	// Around the opaque base pass.
	void begin_base_pass(const uint8_t* scene_renderer, uint32_t group);
	void end_base_pass();

	// When all lights of the world are done: translucent surfaces keep the game's shaders.
	void before_translucency(uint32_t group);

	// When a group is complete.
	void end_group(const uint8_t* scene_renderer, uint32_t group);

	// Draws the opaque base pass of a group.
	using DrawFn = uint64_t (*)(uint8_t* scene_renderer, uint32_t group);

	// Around the game's ray march, and inside it once scene color and depth can be read.
	void begin_march(uint8_t* scene_renderer, bool before_base_pass);
	void scene_color_resolved(DrawFn draw_base_pass);
	void end_march();
}
