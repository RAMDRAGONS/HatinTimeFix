#include "profiler.h"

#include "config.h"
#include "game.h"
#include "locfiles.h"
#include "log.h"
#include "modlist.h"
#include "preload.h"
#include "scriptmodlist.h"
#include "scriptsort.h"
#include "texshare.h"
#include "texstream.h"
#include "usetrace.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <vector>

namespace profiler
{
	namespace
	{
		struct PackageRecord
		{
			std::string name;
			double seconds;
			int64_t commit_delta;
			int64_t object_delta;
			bool mod;
		};

		struct ModInfoRecord
		{
			std::string path;
			double seconds;
			bool load_class;
		};

		struct ModListStats
		{
			int calls = 0;
			double seconds = 0.0;
		};

		std::mutex mutex;
		std::vector<PackageRecord> packages;
		std::vector<ModInfoRecord> mod_infos;
		using CallSite = std::array<uint32_t, 4>;
		std::map<CallSite, std::pair<int, double>> cached_copy_sites; // calls, seconds
		ModListStats mod_list[static_cast<int>(ModListCall::Count)];
		ModListStats gc;
		double longest_gc = 0.0;

		double gb(uint64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
		}

		double mb(int64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0);
		}

		const char* mod_list_name(int kind)
		{
			static const char* names[] = { "rebuild (info only)", "rebuild + ModClass loads", "cached deep copy", "LoadPackage fast lookup",
				"class lookup (one entry)", "object lookup (one entry)", "script copy, prepared" };
			static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(ModListCall::Count));
			return names[kind];
		}
	}

	Memory memory()
	{
		PROCESS_MEMORY_COUNTERS_EX pmc {};
		pmc.cb = sizeof(pmc);
		GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
		return { pmc.PrivateUsage, pmc.WorkingSetSize, pmc.PeakWorkingSetSize, pmc.PagefileUsage, pmc.PeakPagefileUsage };
	}

	Phase::Phase(const char* name) : name_(name), start_(logx::now()), mem_(memory()), objects_(game::object_count())
	{
		if (config::profile)
		{
			logx::write("%s: begin (commit %.2f GB, %lld objects)", name_, gb(mem_.commit), static_cast<long long>(objects_));
		}
	}

	Phase::~Phase()
	{
		if (!config::profile)
		{
			return;
		}
		const Memory now = memory();
		logx::write("%s: %.2f s, commit %.2f -> %.2f GB (peak commit %.2f GB, peak working set %.2f GB), objects %lld -> %lld",
			name_, logx::now() - start_, gb(mem_.commit), gb(now.commit), gb(now.peak_commit),
			gb(now.peak_working_set), static_cast<long long>(objects_), static_cast<long long>(game::object_count()));
	}

	PackageSample begin_package()
	{
		return { logx::now(), memory(), game::object_count() };
	}

	void end_package(const PackageSample& sample, const wchar_t* filename)
	{
		const Memory now = memory();
		PackageRecord r {
			logx::narrow(filename),
			logx::now() - sample.start,
			static_cast<int64_t>(now.commit) - static_cast<int64_t>(sample.mem.commit),
			game::object_count() - sample.objects,
			modlist::is_mod_startup_package(filename),
		};
		if (config::log_every_package)
		{
			logx::write("package %-40s %8.3f s  %+9.1f MB  %+8lld objects%s", r.name.c_str(), r.seconds, mb(r.commit_delta),
				static_cast<long long>(r.object_delta), r.mod ? "  [mod]" : "");
		}
		std::lock_guard lock(mutex);
		packages.push_back(std::move(r));
	}

	void record_mod_list(ModListCall kind, double seconds, int mods)
	{
		CallSite site {};
		if (kind == ModListCall::CachedCopy)
		{
			logx::capture_exe_stack(site.data(), site.size());
		}
		{
			std::lock_guard lock(mutex);
			ModListStats& s = mod_list[static_cast<int>(kind)];
			++s.calls;
			s.seconds += seconds;
			if (kind == ModListCall::CachedCopy)
			{
				auto& entry = cached_copy_sites[site];
				++entry.first;
				entry.second += seconds;
			}
		}
		if (kind == ModListCall::Rebuild || kind == ModListCall::RebuildLoadClasses)
		{
			logx::write("mod list %s: %d mods in %.2f s", mod_list_name(static_cast<int>(kind)), mods, seconds);
		}
	}

	void record_gc(double seconds)
	{
		std::lock_guard lock(mutex);
		++gc.calls;
		gc.seconds += seconds;
		longest_gc = std::max(longest_gc, seconds);
	}

	void record_mod_info(const std::wstring& mod_path, bool load_class, double seconds)
	{
		std::lock_guard lock(mutex);
		mod_infos.push_back({ logx::narrow(mod_path.c_str()), seconds, load_class });
	}

	void summary(const char* reason)
	{
		if (!config::profile)
		{
			return;
		}
		std::lock_guard lock(mutex);
		const Memory m = memory();
		logx::write("==== summary: %s ====", reason);
		logx::write("memory: commit %.2f GB, working set %.2f GB, peak working set %.2f GB, peak commit %.2f GB; %lld objects",
			gb(m.commit), gb(m.working_set), gb(m.peak_working_set), gb(m.peak_commit), static_cast<long long>(game::object_count()));

		for (int i = 0; i < static_cast<int>(ModListCall::Count); ++i)
		{
			if (mod_list[i].calls != 0)
			{
				logx::write("GetLocallyInstalledModList %-26s %6d calls %9.2f s", mod_list_name(i), mod_list[i].calls, mod_list[i].seconds);
			}
		}
		if (gc.calls != 0)
		{
			logx::write("garbage collections: %d, %.2f s in total, longest %.2f s", gc.calls, gc.seconds, longest_gc);
		}
		if (config::skip_missing_localization)
		{
			locfiles::report();
		}
		scriptmodlist::report();
		scriptsort::report();
		texshare::report();
		texstream::report();
		if (config::trace_mod_use)
		{
			usetrace::report();
		}
		if (!cached_copy_sites.empty())
		{
			std::vector<std::pair<CallSite, std::pair<int, double>>> sites(cached_copy_sites.begin(), cached_copy_sites.end());
			std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
			logx::write("cached deep copies by call site (HatinTimeGame.exe RVAs, innermost first):");
			for (size_t i = 0; i < std::min<size_t>(10, sites.size()); ++i)
			{
				logx::write("  %6d calls %8.2f s  %s", sites[i].second.first, sites[i].second.second, logx::describe_exe_stack(sites[i].first.data(), sites[i].first.size()).c_str());
			}
		}

		if (!mod_infos.empty())
		{
			double total[2] = {};
			int count[2] = {};
			for (const auto& r : mod_infos)
			{
				total[r.load_class] += r.seconds;
				++count[r.load_class];
			}
			logx::write("GetGameModInfoFromFile: %d info-only calls %.2f s, %d with ModClass load %.2f s", count[0], total[0], count[1], total[1]);
			std::vector<const ModInfoRecord*> sorted;
			for (const auto& r : mod_infos)
			{
				sorted.push_back(&r);
			}
			std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->seconds > b->seconds; });
			for (size_t i = 0; i < std::min<size_t>(15, sorted.size()); ++i)
			{
				logx::write("  %8.3f s %s %s", sorted[i]->seconds, sorted[i]->load_class ? "class" : "info ", sorted[i]->path.c_str());
			}
		}

		if (!packages.empty())
		{
			double mod_seconds = 0.0;
			double other_seconds = 0.0;
			int64_t mod_bytes = 0;
			int mods = 0;
			for (const auto& p : packages)
			{
				(p.mod ? mod_seconds : other_seconds) += p.seconds;
				if (p.mod)
				{
					mod_bytes += p.commit_delta;
					++mods;
				}
			}
			logx::write("LoadPackage (outermost calls): %zu packages; %d mod startup packages %.2f s %+.1f MB, others %.2f s",
				packages.size(), mods, mod_seconds, mb(mod_bytes), other_seconds);

			std::vector<const PackageRecord*> sorted;
			for (const auto& p : packages)
			{
				sorted.push_back(&p);
			}
			std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->seconds > b->seconds; });
			logx::write("slowest packages:");
			for (size_t i = 0; i < std::min<size_t>(25, sorted.size()); ++i)
			{
				logx::write("  %8.3f s %+9.1f MB %s", sorted[i]->seconds, mb(sorted[i]->commit_delta), sorted[i]->name.c_str());
			}
			std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->commit_delta > b->commit_delta; });
			logx::write("largest packages (commit added while loading):");
			for (size_t i = 0; i < std::min<size_t>(25, sorted.size()); ++i)
			{
				logx::write("  %+9.1f MB %8.3f s %s", mb(sorted[i]->commit_delta), sorted[i]->seconds, sorted[i]->name.c_str());
			}
		}

		preload::report();
	}
}
