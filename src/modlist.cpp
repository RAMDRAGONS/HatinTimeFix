#include "modlist.h"

#include "config.h"
#include "game.h"
#include "hooks.h"
#include "log.h"

#include <windows.h>

#include <cstring>
#include <cwctype>
#include <functional>
#include <unordered_set>

namespace modlist
{
	namespace
	{
		std::unordered_set<std::wstring> mod_packages;
		std::unordered_set<std::wstring> disabled_paths;

		void for_each_installed_mod(const std::function<void(const uint8_t*)>& fn)
		{
			ue3::TArray<uint8_t> list {};
			hooks::original::get_mod_list(&list, 0);
			for (int32_t i = 0; i < list.num; ++i)
			{
				fn(list.data + i * ue3::mod_info::size);
			}
			for (int32_t i = 0; i < list.num; ++i)
			{
				game::sym.mod_info_dtor(list.data + i * ue3::mod_info::size);
			}
			if (list.data != nullptr)
			{
				game::sym.app_free(list.data);
			}
		}

		bool is_enabled(const uint8_t* mod)
		{
			const uint32_t flags = ue3::mod_info::get_flags(mod);
			return (flags & (ue3::mod_info::flag_enabled | ue3::mod_info::flag_dlc)) != 0;
		}
	}

	std::wstring lower(const wchar_t* s)
	{
		std::wstring out = s != nullptr ? s : L"";
		for (wchar_t& c : out)
		{
			c = static_cast<wchar_t>(towlower(c));
		}
		return out;
	}

	void on_startup_package_names(ue3::TArray<ue3::FString>* names)
	{
		if (hooks::original::get_mod_list == nullptr || game::sym.mod_info_dtor == nullptr || game::sym.app_free == nullptr)
		{
			return;
		}

		std::unordered_set<std::wstring> enabled_names;
		std::unordered_set<std::wstring> disabled_names;
		mod_packages.clear();
		disabled_paths.clear();
		int mods = 0;
		int disabled = 0;

		for_each_installed_mod([&](const uint8_t* mod)
		{
			++mods;
			const bool enabled = is_enabled(mod);
			auto add = [&](const ue3::FString& name)
			{
				if (name.len() == 0)
				{
					return;
				}
				std::wstring key = lower(name.c_str());
				(enabled ? enabled_names : disabled_names).insert(key);
				mod_packages.insert(std::move(key));
			};
			add(ue3::mod_info::str(mod, ue3::mod_info::script_package_name));
			const auto& startup = ue3::mod_info::str_array(mod, ue3::mod_info::startup_package_names);
			for (int32_t i = 0; i < startup.num; ++i)
			{
				add(startup.data[i]);
			}
			if (!enabled)
			{
				++disabled;
				disabled_paths.insert(lower(ue3::mod_info::str(mod, ue3::mod_info::package_path).c_str()));
			}
		});

		int mod_entries = 0;
		for (int32_t i = 0; i < names->num; ++i)
		{
			mod_entries += mod_packages.count(lower(names->data[i].c_str())) != 0;
		}
		logx::write("startup packages: %d total, %d from %d installed mods (%d disabled)", names->num, mod_entries, mods, disabled);

		if (!config::skip_disabled_mods || disabled == 0)
		{
			return;
		}

		int32_t kept = 0;
		for (int32_t i = 0; i < names->num; ++i)
		{
			ue3::FString& name = names->data[i];
			const std::wstring key = lower(name.c_str());
			if (disabled_names.count(key) != 0 && enabled_names.count(key) == 0)
			{
				logx::write("  skipping disabled mod package %s", logx::narrow(name.c_str()).c_str());
				game::free_string(name);
				continue;
			}
			names->data[kept++] = name;
		}
		logx::write("  %d disabled mod packages left out of startup", names->num - kept);
		names->num = kept;
	}

	bool is_mod_startup_package(const wchar_t* package_name)
	{
		return mod_packages.count(lower(package_name)) != 0;
	}

	size_t mod_startup_package_count()
	{
		return mod_packages.size();
	}

	bool is_disabled_path(const std::wstring& mod_path)
	{
		return disabled_paths.count(lower(mod_path.c_str())) != 0;
	}

	bool fast_lookup_available()
	{
		const auto& s = game::sym;
		return s.mod_list_state != nullptr && s.mod_list_forced != nullptr && s.mod_list_lock != nullptr
			&& s.loaded_game_mods != nullptr && s.mod_info_copy != nullptr && s.app_realloc != nullptr
			&& s.to_full_path != nullptr && s.package_file_cache != nullptr && s.load_package_mod_list_return != 0;
	}

	namespace
	{
		// Caller holds the mod list lock.
		void copy_single(ue3::TArray<uint8_t>* out, const uint8_t* match)
		{
			*out = {};
			if (match == nullptr)
			{
				return;
			}
			out->data = static_cast<uint8_t*>(game::sym.app_realloc(nullptr, ue3::mod_info::size, 8));
			game::sym.mod_info_copy(out->data, match);
			out->num = 1;
			out->max = 1;
		}
	}

	void class_lookup(ue3::TArray<uint8_t>* out, const void* mod_class)
	{
		EnterCriticalSection(game::sym.mod_list_lock);
		const ue3::TArray<uint8_t>& list = *game::sym.loaded_game_mods;
		const uint8_t* match = nullptr;
		for (int32_t i = 0; i < list.num && match == nullptr; ++i)
		{
			const uint8_t* mod = list.data + i * ue3::mod_info::size;
			const void* candidate = ue3::object::field<const void*>(mod, ue3::mod_info::mod_class);
			match = candidate != nullptr && candidate == mod_class ? mod : nullptr;
		}
		copy_single(out, match);
		LeaveCriticalSection(game::sym.mod_list_lock);
	}

	void package_name_lookup(ue3::TArray<uint8_t>* out, uint64_t package)
	{
		EnterCriticalSection(game::sym.mod_list_lock);
		const ue3::TArray<uint8_t>& list = *game::sym.loaded_game_mods;
		const uint8_t* match = nullptr;
		for (int32_t i = 0; i < list.num && match == nullptr; ++i)
		{
			const uint8_t* mod = list.data + i * ue3::mod_info::size;
			// FNAME_Find rather than the engine's FNAME_Add: a name not in the table cannot
			// equal the package's, so the result is the same without growing the table.
			uint64_t name = 0;
			game::sym.name_ctor(&name, ue3::mod_info::str(mod, ue3::mod_info::script_package_name).c_str(), 0);
			match = name != 0 && name == package ? mod : nullptr;
		}
		copy_single(out, match);
		LeaveCriticalSection(game::sym.mod_list_lock);
	}

	void fast_lookup(ue3::TArray<uint8_t>* out, const wchar_t* package_name)
	{
		*out = {};
		const std::wstring full_path = game::find_package_file_full(package_name);

		EnterCriticalSection(game::sym.mod_list_lock);
		const ue3::TArray<uint8_t>& list = *game::sym.loaded_game_mods;
		const uint8_t* match = nullptr;
		for (int32_t i = 0; i < list.num && match == nullptr; ++i)
		{
			const uint8_t* mod = list.data + i * ue3::mod_info::size;
			if (_wcsicmp(ue3::mod_info::str(mod, ue3::mod_info::script_package_name).c_str(), package_name) == 0
				|| _wcsicmp(ue3::mod_info::str(mod, ue3::mod_info::first_map).c_str(), package_name) == 0)
			{
				match = mod;
				break;
			}
			// A package file inside the mod's folder.
			const ue3::FString& folder = ue3::mod_info::str(mod, ue3::mod_info::package_path);
			if (folder.num >= 2)
			{
				const size_t len = static_cast<size_t>(folder.num - 1);
				if (full_path.size() >= len && _wcsnicmp(full_path.c_str(), folder.c_str(), len) == 0)
				{
					match = mod;
				}
			}
		}
		copy_single(out, match);
		LeaveCriticalSection(game::sym.mod_list_lock);
	}
}
