#include "gamepad.h"

#include "config.h"
#include "game.h"
#include "log.h"
#include "switchprompts.h"

#include <windows.h>

#include <vector>

namespace gamepad
{
	namespace
	{
		constexpr size_t setup_file_name = 16; // FString in HatControllerSetup

		std::wstring config_dir;

		// The game marks an empty slot as connected to have it read, and leaves it so while its
		// window has no focus. Reading a pad sets 0 or 1, so what still has this was not read.
		constexpr int32_t not_read = 2;
		std::vector<bool> connected_pads;

		int32_t& connected(int32_t index)
		{
			return *reinterpret_cast<int32_t*>(game::sym.pads->data + index * ue3::pad::size + ue3::pad::connected);
		}

		const wchar_t* file_name(const void* setup)
		{
			return reinterpret_cast<const ue3::FString*>(static_cast<const uint8_t*>(setup) + setup_file_name)->c_str();
		}
	}

	void set_config_dir(const std::wstring& dir)
	{
		config_dir = dir;
	}

	void* choose_setup(void* matched, void* fallback)
	{
		if (matched == nullptr || matched == fallback)
		{
			return fallback;
		}
		// The stock files list DirectInput button numbers for pads that Wine and XInput
		// wrappers present as XInput, so a GUID match alone would scramble the binds.
		const std::wstring path = config_dir + file_name(matched);
		wchar_t value[16] {};
		GetPrivateProfileStringW(L"Configuration", L"XInput", L"", value, 16, path.c_str());
		if (_wcsicmp(value, L"true") != 0 && wcscmp(value, L"1") != 0)
		{
			logx::write("gamepad: %s matches this XInput pad but is not marked XInput=TRUE; keeping the default", logx::narrow(file_name(matched)).c_str());
			return fallback;
		}
		logx::write("gamepad: XInput pad uses %s", logx::narrow(file_name(matched)).c_str());
		if (config::all_switch_prompts)
		{
			switchprompts::install();
		}
		return matched;
	}

	void before_poll()
	{
		for (int32_t i = 0; i < game::sym.pads->num; ++i)
		{
			if (connected(i) != 0)
			{
				connected(i) = not_read;
			}
		}
	}

	void after_poll()
	{
		const auto& s = game::sym;
		connected_pads.resize(s.pads->num);
		bool arrived = false;
		for (int32_t i = 0; i < s.pads->num; ++i)
		{
			if (connected(i) == not_read)
			{
				connected(i) = 1;
				continue;
			}
			const bool now = connected(i) != 0;
			arrived |= now && !connected_pads[i];
			connected_pads[i] = now;
		}
		if (!arrived || *s.engine == nullptr)
		{
			return;
		}
		// The game looks a player's setup up when the player is created, before any XInput pad
		// counts as connected, and then only when the player changes to another device.
		const auto& players = *reinterpret_cast<const ue3::TArray<void*>*>(*s.engine + ue3::engine::game_players);
		for (int32_t i = 0; i < players.num; ++i)
		{
			if (players.data[i] != nullptr)
			{
				s.update_controller_setup(players.data[i]);
			}
		}
		logx::write("gamepad: a controller connected, updated the prompts of %d player(s)", players.num);
	}
}
