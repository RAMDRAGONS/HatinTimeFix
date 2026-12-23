#pragma once

struct IDirect3DDevice9;

// Times the game's rendering pass by pass, on the GPU and on the rendering thread, and
// writes averages to HatinTimeFix.gpu.tsv every few seconds. Rendering thread only.
namespace gpupasses
{
	// `device` is null once the game has destroyed its device.
	void device_changed(IDirect3DDevice9* device);
	void release_queries();
}
