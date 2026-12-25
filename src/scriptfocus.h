#pragma once

// Scripted cameras that blur what they look at. The shop, the decoration stand and the shop of
// Vanessa's Curse place their camera at a distance that depends on what is in front of it, and
// pass that distance on for the width of the focused range, but always focus 180 units away.
namespace scriptfocus
{
	// Takes over the functions that make these settings, in the script packages loaded now. Game
	// thread, every frame.
	void update();
}
