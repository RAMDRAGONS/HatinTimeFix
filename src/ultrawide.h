#pragma once

#include <cstdint>

// Screens wider than 16:9: the picture keeps the height a 16:9 screen shows, and dialogue and
// HUD parts sized by the width of the screen keep their 16:9 size.
namespace ultrawide
{
	// Called before the view of a local player is set up. Fits the HUD to the size of
	// `viewport` and returns how many times wider than on a 16:9 screen the view should be.
	float begin_view(const uint8_t* player, void* viewport);
}
