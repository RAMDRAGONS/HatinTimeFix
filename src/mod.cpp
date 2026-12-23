#include "allocator.h"
#include "config.h"
#include "crashlog.h"
#include "game.h"
#include "gamepad.h"
#include "hooks.h"
#include "log.h"
#include "objhash.h"
#include "preload.h"
#include "profiler.h"
#include "vmtrack.h"
#include "usetrace.h"

#include <windows.h>

#include <string>

namespace
{
	std::wstring module_dir(HMODULE module)
	{
		wchar_t path[MAX_PATH] {};
		GetModuleFileNameW(module, path, MAX_PATH);
		std::wstring dir = path;
		const size_t slash = dir.find_last_of(L"\\/");
		return slash != std::wstring::npos ? dir.substr(0, slash) : L".";
	}

	bool is_game_process()
	{
		wchar_t path[MAX_PATH] {};
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		const wchar_t* name = wcsrchr(path, L'\\');
		name = name != nullptr ? name + 1 : path;
		// The editor and the tools also load dinput8; only the game is handled.
		return _wcsicmp(name, L"HatinTimeGame.exe") == 0;
	}

	bool started = false;

	void start(HMODULE self)
	{
		if (!is_game_process())
		{
			return;
		}
		const std::wstring dir = module_dir(self);
		config::load(dir + L"\\HatinTimeFix.ini");
		if (!config::enabled)
		{
			return;
		}
		logx::open(dir + L"\\HatinTimeFix.log");
		preload::set_manifest_path(dir + L"\\HatinTimeFix.loadorder");
		gamepad::set_config_dir(dir + L"\\..\\..\\HatinTimeGame\\Config\\Gamepads\\");
		usetrace::set_output_path(dir + L"\\HatinTimeFix.used.tsv");
		started = true;
		logx::write("HatinTimeFix: profile=%d log_every_package=%d sample_startup=%d preload_window_mb=%d fast_lookup=%d skip_disabled=%d census=%d track_allocations=%d allocator_collect=%d strip_source_art=%d",
			config::profile, config::log_every_package, config::sample_startup, config::mod_preload_window_mb, config::fast_load_package_lookup,
			config::skip_disabled_mods, config::census, config::track_allocations, config::allocator_collect, config::strip_source_art);
		crashlog::install();
		if (!allocator::init())
		{
			config::allocator_collect = false;
		}
		if (config::large_object_hash)
		{
			objhash::enlarge();
		}
		game::resolve();
		if (config::allocator_lockless)
		{
			allocator::make_lockless();
		}
		if (hooks::install() && config::track_allocations)
		{
			vmtrack::install();
		}
	}
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		DisableThreadLibraryCalls(instance);
		start(instance);
	}
	else if (reason == DLL_PROCESS_DETACH && started)
	{
		// reserved != null: the process is exiting and other threads are already gone.
		if (reserved != nullptr)
		{
			profiler::summary("process exit");
		}
		logx::close();
	}
	return TRUE;
}
