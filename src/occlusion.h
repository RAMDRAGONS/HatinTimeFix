#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3D9;
struct IDirect3D9Ex;
struct IDirect3DDevice9;

// Ambient occlusion in place of the game's own: XeGTAO at full resolution, reading the depth
// buffer itself instead of the 16-bit depth kept next to the scene's color. Also adds bounce
// light, which is found in the same way. Rendering thread only.
namespace occlusion
{
	// FAmbientOcclusionSceneProxy field: float, the darkest result. 1 is no occlusion at all.
	constexpr size_t proxy_minimum = 40;

	// Compiles the shaders in the background.
	void install();

	// The game creates its depth buffer in the same call as the device, so waiting for that call to
	// return would miss it. Either can be null.
	void before_device_creation(IDirect3D9* direct3d, IDirect3D9Ex* direct3d_ex);

	// `device` is null once the game has destroyed its device.
	void device_changed(IDirect3DDevice9* device);

	// The world's color and depth targets are bound.
	void begin_base_pass(uint32_t group);
	void end_group(uint32_t group);

	// Before the game decides whether a view gets ambient occlusion.
	void prepare_view(uint8_t* view);

	// Instead of FAmbientOcclusionSceneProxy::Render, once it would draw. False leaves it to the
	// game.
	bool render(const uint8_t* proxy, const uint8_t* view);
}
