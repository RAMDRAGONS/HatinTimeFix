#pragma once

#include <cstddef>
#include <cstdint>

struct IDirect3DDevice9;
struct IDirect3DPixelShader9;
struct IDirect3DTexture9;

// Records what the reflections were made from over a short time after a key is pressed, so they
// can be traced again outside the game. The frames stay in video memory until the end, to not
// slow the game down while something moves. Rendering thread only.
namespace reflectioncapture
{
	struct Textures
	{
		IDirect3DTexture9* scene;
		IDirect3DTexture9* normals;
		IDirect3DTexture9* surfaces;
		IDirect3DTexture9* reflections;
	};

	// Starts recording if the key went down since the last frame, and saves a finished recording.
	void begin_frame(IDirect3DDevice9* device);

	// Whether this frame is recorded.
	bool active();

	// A draw of the pass that records the reflective surfaces.
	void add_draw(uint32_t primitives, IDirect3DPixelShader9* shader, bool records);

	// The constants of the bound ray march. The first time also its code and textures.
	void add_inputs();
	void add_frame(const uint8_t* view, size_t view_size, const Textures& textures);

	// Before every Reset: drops a recording.
	void release_video_memory();
}
