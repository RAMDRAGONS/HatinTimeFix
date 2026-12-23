#include "gamepad.h"

#include "config.h"
#include "log.h"
#include "switchprompts.h"

#include <windows.h>

namespace gamepad
{
	namespace
	{
		constexpr size_t setup_file_name = 16; // FString in HatControllerSetup

		std::wstring config_dir;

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
}
