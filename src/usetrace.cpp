#include "usetrace.h"

#include "config.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "modlist.h"

#include <array>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace usetrace
{
	namespace
	{
		enum class Reason : uint8_t
		{
			Constructed,
			FoundByName,
			LoadedByName,
			Enumerated,
			ImportedByOther, // by a package that is not a mod startup package, such as a map
			ImportedByMod,   // by another mod startup package
			Count,
		};

		const char* reason_name(Reason r)
		{
			static const char* names[] = { "constructed", "found by name", "loaded by name", "enumerated", "imported", "imported by mod" };
			static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(Reason::Count));
			return names[static_cast<int>(r)];
		}

		struct Use
		{
			std::wstring package;
			std::wstring path;
			std::wstring klass;
			Reason reason;
			std::wstring context;
			double time;
			std::array<uint32_t, 8> stack; // HatinTimeGame.exe RVAs, innermost first
		};

		std::mutex mutex;
		std::wstring output_path;
		// Outermost package object to its name when it is a mod startup package, empty otherwise.
		std::unordered_map<const void*, std::wstring> package_names;
		// Kinds of use already recorded per object, one bit per Reason.
		std::unordered_map<const void*, uint8_t> seen;
		std::vector<Use> uses;

		const void* outermost(const void* object)
		{
			const void* outer;
			while ((outer = ue3::object::field<const void*>(object, ue3::object::outer)) != nullptr)
			{
				object = outer;
			}
			return object;
		}

		const std::wstring& mod_package_of(const void* object)
		{
			const void* package = outermost(object);
			const auto it = package_names.find(package);
			if (it != package_names.end())
			{
				return it->second;
			}
			std::wstring name = game::object_name(package);
			if (!modlist::is_mod_startup_package(name.c_str()))
			{
				name.clear();
			}
			return package_names.emplace(package, std::move(name)).first->second;
		}

		std::wstring path_of(const void* object)
		{
			std::wstring path = game::object_name(object);
			for (const void* outer = ue3::object::field<const void*>(object, ue3::object::outer); outer != nullptr;
				 outer = ue3::object::field<const void*>(outer, ue3::object::outer))
			{
				path = game::object_name(outer) + L"." + path;
			}
			return path;
		}

		// LoadPackage's argument, which may be a path with an extension.
		std::wstring loading_name()
		{
			const wchar_t* loading = hooks::loading_package();
			if (loading == nullptr)
			{
				return {};
			}
			std::wstring name = loading;
			const size_t slash = name.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
			{
				name.erase(0, slash + 1);
			}
			const size_t dot = name.find_last_of(L'.');
			if (dot != std::wstring::npos)
			{
				name.erase(dot);
			}
			return name;
		}

		void record(const void* object, Reason reason, std::wstring context = {})
		{
			if (object == nullptr)
			{
				return;
			}
			std::lock_guard lock(mutex);
			const auto bit = static_cast<uint8_t>(1u << static_cast<unsigned>(reason));
			const auto known = seen.find(object);
			if (known != seen.end() && (known->second & bit) != 0)
			{
				return;
			}
			const std::wstring& package = mod_package_of(object);
			if (package.empty())
			{
				return;
			}
			// Uses while a package loads belong to that package: a mod's own, or another
			// package that depends on it.
			std::wstring loading = loading_name();
			if (_wcsicmp(loading.c_str(), package.c_str()) == 0)
			{
				return;
			}
			if (context.empty() && !loading.empty())
			{
				context = L"loading " + loading;
			}
			seen[object] |= bit;
			std::array<uint32_t, 8> stack {};
			logx::capture_exe_stack(stack.data(), stack.size());
			uses.push_back({ package, path_of(object), game::object_name(ue3::object::field<const void*>(object, ue3::object::klass)), reason,
				std::move(context), logx::now(), stack });
		}
	}

	void set_output_path(const std::wstring& path)
	{
		output_path = path;
	}

	void on_construct(const void* klass)
	{
		record(klass, Reason::Constructed);
	}

	void on_found_by_name(const void* object)
	{
		record(object, Reason::FoundByName);
	}

	void on_loaded_by_name(const void* object)
	{
		record(object, Reason::LoadedByName);
	}

	void on_enumerated(const ue3::FString* base, const ue3::TArray<void*>* classes)
	{
		if (classes == nullptr || classes->data == nullptr)
		{
			return;
		}
		const std::wstring name = base != nullptr && base->len() != 0 ? base->c_str() : L"";
		for (int32_t i = 0; i < classes->num; ++i)
		{
			record(classes->data[i], Reason::Enumerated, name);
		}
	}

	void on_import(const uint8_t* linker, const void* object)
	{
		if (object == nullptr || linker == nullptr)
		{
			return;
		}
		const void* importer = ue3::object::field<const void*>(linker, ue3::linker::root);
		if (importer == nullptr)
		{
			return;
		}
		std::wstring importer_name;
		Reason reason;
		{
			// Most imports point at the base game; settle those before naming anything.
			std::lock_guard lock(mutex);
			const std::wstring& package = mod_package_of(object);
			if (package.empty())
			{
				return;
			}
			importer_name = mod_package_of(importer);
			if (_wcsicmp(package.c_str(), importer_name.c_str()) == 0)
			{
				return;
			}
			reason = importer_name.empty() ? Reason::ImportedByOther : Reason::ImportedByMod;
		}
		if (importer_name.empty())
		{
			importer_name = game::object_name(importer);
		}
		record(object, reason, std::move(importer_name));
	}

	void report()
	{
		std::lock_guard lock(mutex);
		size_t by_reason[static_cast<size_t>(Reason::Count)] = {};
		std::unordered_set<std::wstring> packages;
		std::unordered_set<std::wstring> packages_outside_mods;
		for (const Use& u : uses)
		{
			++by_reason[static_cast<size_t>(u.reason)];
			packages.insert(u.package);
			if (u.reason != Reason::ImportedByMod)
			{
				packages_outside_mods.insert(u.package);
			}
		}
		std::string counts;
		for (size_t i = 0; i < static_cast<size_t>(Reason::Count); ++i)
		{
			char part[64];
			std::snprintf(part, sizeof(part), "%s%zu %s", i == 0 ? "" : ", ", by_reason[i], reason_name(static_cast<Reason>(i)));
			counts += part;
		}
		logx::write("mod object use: %zu uses of %zu objects (%s); %zu of %zu mod startup packages touched, %zu by something other than another mod",
			uses.size(), seen.size(), counts.c_str(), packages.size(), modlist::mod_startup_package_count(), packages_outside_mods.size());
		if (output_path.empty())
		{
			return;
		}
		FILE* f = _wfopen(output_path.c_str(), L"w, ccs=UTF-8");
		if (f == nullptr)
		{
			return;
		}
		std::fwprintf(f, L"time\tpackage\treason\tclass\tobject\tcontext\tstack\n");
		for (const Use& u : uses)
		{
			std::fwprintf(f, L"%.3f\t%ls\t%hs\t%ls\t%ls\t%ls\t%hs\n", u.time, u.package.c_str(), reason_name(u.reason), u.klass.c_str(), u.path.c_str(),
				u.context.c_str(), logx::describe_exe_stack(u.stack.data(), u.stack.size()).c_str());
		}
		std::fclose(f);
	}
}
