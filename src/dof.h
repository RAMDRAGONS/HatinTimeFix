#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3DDevice9;

// Depth of field in place of the game's Complex one, which draws a sprite for every blurred
// pixel and costs more the larger the blur is. Rendering thread only.
namespace dof
{
	// FDOFAndBloomPostProcessSceneProxy fields, all float.
	constexpr size_t proxy_kernel_size = 16;
	constexpr size_t proxy_most_near = 24;
	constexpr size_t proxy_least = 28;
	constexpr size_t proxy_most_far = 32;
	constexpr size_t proxy_type = 88; // int32, 0 for the Standard blur

	// The view's FDepthOfFieldParams.
	struct Focus
	{
		float distance;
		float range; // to full blur
		float exponent;
		float most_near;
		float least;
		float most_far;
	};

	// Compiles the shaders in the background.
	void install();

	// `device` is null once the game has destroyed its device.
	void device_changed(IDirect3DDevice9* device);

	// Around RenderBokehDOF, which binds and clears the layers and then draws all sprites at once.
	// `size` is the diameter of the largest sprites, in half size pixels.
	void begin_sprites(const uint8_t* view, const Focus& focus, float size);
	void end_sprites();
}
