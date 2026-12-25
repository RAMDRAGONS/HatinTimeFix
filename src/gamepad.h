#pragma once

#include "ue3.h"

#include <cstdint>
#include <string>

namespace gamepad
{
	// Folder of the game's gamepad files, with a trailing backslash.
	void set_config_dir(const std::wstring& dir);

	// The controller setup to give an XInput pad: `matched`, the one listing the pad's GUID,
	// when its file is written for XInput, otherwise `fallback` (Xbox360.ini).
	void* choose_setup(void* matched, void* fallback);

	// Around the game's reading of all pads: gives the players the setup of a pad that connected.
	void before_poll();
	void after_poll();
}
