#pragma once

#include <cstdint>

// Canvas.PushMaskRegion, which HUDs use to cut things off at the edge of a window. The engine
// draws the region into the stencil of the scene's depth buffer and lets HUD drawing through
// wherever that is not zero. It only zeroes it afterwards, so whatever the scene left there lets
// drawing through as well.
namespace hudmask
{
	// Whether the engine can clear the stencil the way it does itself.
	bool available();

	// Before a region is drawn. Rendering thread.
	void clear();

	// In split screen the engine first draws the player's part of the screen as a region, to keep
	// the HUD inside it. clear() removes that again, so the region that follows is cut to it.
	// Game thread.
	class Region
	{
	public:
		// `region` is the FCanvas mask about to be drawn.
		Region(const uint8_t* canvas, const float* region);
		const float* get() const { return region_; }

	private:
		static constexpr int floats = 24;
		const float* region_;
		float cut_[floats];
	};
}
