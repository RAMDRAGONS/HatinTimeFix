#pragma once

#include <cstdint>

// A cube map scene capture renders the scene six times, once per face, every time it
// updates. At the default 30 updates a second and a 60 fps frame rate that lands all six on
// every other frame, which alternates a light frame with one several times heavier. This
// renders one face per update instead, at six times the update rate: each frame carries a
// sixth of the cost, and the whole cube still refreshes no more often than the map asked.
namespace cubecapture
{
	// `capture_scene` is FSceneCaptureProbeCube::CaptureScene. Returns false when its code
	// does not look as expected.
	bool install(uintptr_t capture_scene);

	// Wraps CaptureScene on the rendering thread.
	class Scope
	{
	public:
		explicit Scope(uint8_t* probe);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		uint8_t* probe_ = nullptr;
		float interval_ = 0.0f;
		float last_capture_ = 0.0f;
	};
}
