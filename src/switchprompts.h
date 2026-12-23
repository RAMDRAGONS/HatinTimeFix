#pragma once

namespace switchprompts
{
	// Makes the world prompts for Interact and Attack use the Switch artwork for every button
	// that has some. The scripts leave out B, Y and D-Pad Left for Interact (a blank red
	// prompt) and A, X and D-Pad Right for Attack. Needs the game's script packages loaded;
	// does nothing once it has succeeded.
	void install();
}
