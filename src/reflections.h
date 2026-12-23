#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3DDevice9;

// Screen-space reflections, as in a few November 2026 builds of the experimental branch: rays
// marched through the finished frame's color and depth replace the cube map reflection of
// shiny materials in the next frame. Those builds shipped recompiled materials; here the
// game's own shaders are rewritten the first time they draw. Rendering thread only.
namespace reflections
{
	// FD3D9DynamicRHI fields.
	constexpr size_t rhi_direct3d = 44;       // IDirect3D9*
	constexpr size_t rhi_direct3d_ex = 52;    // IDirect3D9Ex*, null when not in use
	constexpr size_t rhi_device = 60;         // IDirect3DDevice9*
	constexpr size_t rhi_viewport_count = 92; // int32, the device is destroyed at 0

	// Compiles the ray march and builds its noise in the background.
	void install();

	// Around the game's (re)creation of its Direct3D device.
	void before_device_update(uint8_t* rhi);
	void after_device_update(uint8_t* rhi);

	// Around the opaque base pass: mixes in the last reflections and records reflective
	// surfaces.
	void begin_base_pass(const uint8_t* scene_renderer, uint32_t group);
	void end_base_pass();

	// Around the end of the world pass, when all lights are done: translucent surfaces keep
	// the game's shaders, then the frame is complete and the rays are marched.
	void before_translucency(uint32_t group);
	void after_translucency(const uint8_t* scene_renderer, uint32_t group);
}
