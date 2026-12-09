#include "alloctrack.h"

#include "config.h"
#include "game.h"
#include "log.h"
#include "modlist.h"
#include "profiler.h"

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alloctrack
{
	namespace
	{
		using MallocFn = void* (*)(void* self, uint32_t size, uint32_t alignment);
		using ReallocFn = void* (*)(void* self, void* ptr, uint32_t size, uint32_t alignment);
		using FreeFn = void (*)(void* self, void* ptr);
		using PreloadFn = void (*)(void* archive, void* object);

		MallocFn original_malloc = nullptr;
		ReallocFn original_realloc = nullptr;
		FreeFn original_free = nullptr;
		PreloadFn original_preload = nullptr;
		std::atomic<bool> installed { false };

		// Return addresses inside HatinTimeGame.exe, innermost first, as RVAs; 0 past the end.
		constexpr size_t site_frames = 5;
		using Site = std::array<uint32_t, site_frames>;

		struct Entry
		{
			uint32_t size;
			uint16_t package;
			uint16_t zone;
			Site site;
		};

		Site capture_site()
		{
			Site site;
			logx::capture_exe_stack(site.data(), site.size());
			return site;
		}

		struct SiteHash
		{
			size_t operator()(const Site& s) const
			{
				size_t h = 0;
				for (uint32_t f : s)
				{
					h = h * 0x9E3779B97F4A7C15ull ^ f;
				}
				return h;
			}
		};

		// Sharded so allocator threads rarely contend; the tables use the CRT heap, never
		// GMalloc, so tracking cannot recurse.
		struct Shard
		{
			SRWLOCK lock = SRWLOCK_INIT;
			std::unordered_map<uintptr_t, Entry> live;
		};
		constexpr size_t shard_count = 256;
		Shard shards[shard_count];

		Shard& shard_of(uintptr_t p)
		{
			return shards[(p >> 4 ^ p >> 12) & (shard_count - 1)];
		}

		thread_local uint16_t current_package = 0;
		thread_local uint16_t current_zone = 0;

		std::mutex tags_mutex;
		std::vector<std::string> tag_names { "-" };
		std::unordered_map<std::string, uint16_t> tag_ids { { "-", 0 } };
		std::unordered_map<const void*, uint16_t> class_tags;

		uint16_t tag(const std::string& name)
		{
			std::lock_guard lock(tags_mutex);
			auto it = tag_ids.find(name);
			if (it != tag_ids.end())
			{
				return it->second;
			}
			if (tag_names.size() >= 0xFFFF)
			{
				return 0;
			}
			const auto id = static_cast<uint16_t>(tag_names.size());
			tag_names.push_back(name);
			tag_ids.emplace(name, id);
			return id;
		}

		uint16_t class_tag(const void* object)
		{
			const void* klass = object != nullptr ? ue3::object::field<const void*>(object, ue3::object::klass) : nullptr;
			if (klass == nullptr)
			{
				return 0;
			}
			{
				std::lock_guard lock(tags_mutex);
				auto it = class_tags.find(klass);
				if (it != class_tags.end())
				{
					return it->second;
				}
			}
			const uint16_t id = tag(logx::narrow(game::object_name(klass).c_str()));
			std::lock_guard lock(tags_mutex);
			class_tags.emplace(klass, id);
			return id;
		}

		void track(void* p, uint32_t size)
		{
			if (p == nullptr)
			{
				return;
			}
			const auto key = reinterpret_cast<uintptr_t>(p);
			Shard& s = shard_of(key);
			const Site site = config::track_allocation_sites ? capture_site() : Site {};
			AcquireSRWLockExclusive(&s.lock);
			s.live[key] = { size, current_package, current_zone, site };
			ReleaseSRWLockExclusive(&s.lock);
		}

		void untrack(void* p)
		{
			if (p == nullptr)
			{
				return;
			}
			const auto key = reinterpret_cast<uintptr_t>(p);
			Shard& s = shard_of(key);
			AcquireSRWLockExclusive(&s.lock);
			s.live.erase(key);
			ReleaseSRWLockExclusive(&s.lock);
		}

		void* detour_malloc(void* self, uint32_t size, uint32_t alignment)
		{
			void* p = original_malloc(self, size, alignment);
			track(p, size);
			return p;
		}

		void* detour_realloc(void* self, void* ptr, uint32_t size, uint32_t alignment)
		{
			void* p = original_realloc(self, ptr, size, alignment);
			if (ptr != nullptr && (p != nullptr || size == 0))
			{
				untrack(ptr);
			}
			if (size != 0)
			{
				track(p, size);
			}
			return p;
		}

		void detour_free(void* self, void* ptr)
		{
			untrack(ptr);
			original_free(self, ptr);
		}

		void detour_preload(void* archive, void* object)
		{
			const uint16_t previous = current_zone;
			current_zone = class_tag(object);
			original_preload(archive, object);
			current_zone = previous;
		}

		double mb(uint64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0);
		}

		template <class Map, class Name>
		void log_top(const char* title, const Map& totals, size_t count, Name name)
		{
			std::vector<std::pair<typename Map::key_type, uint64_t>> sorted(totals.begin(), totals.end());
			std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
			logx::write("%s:", title);
			for (size_t i = 0; i < std::min(count, sorted.size()); ++i)
			{
				logx::write("  %9.1f MB  %s", mb(sorted[i].second), name(sorted[i].first).c_str());
			}
		}
	}

	bool install()
	{
		void** gmalloc = game::sym.gmalloc;
		if (gmalloc == nullptr || *gmalloc == nullptr)
		{
			logx::write("allocation tracking: GMalloc not available");
			return false;
		}
		void** vtable = *static_cast<void***>(*gmalloc);
		struct Target
		{
			void* fn;
			void* detour;
			void** original;
		} targets[] = {
			{ vtable[2], reinterpret_cast<void*>(&detour_malloc), reinterpret_cast<void**>(&original_malloc) },
			{ vtable[3], reinterpret_cast<void*>(&detour_realloc), reinterpret_cast<void**>(&original_realloc) },
			{ vtable[4], reinterpret_cast<void*>(&detour_free), reinterpret_cast<void**>(&original_free) },
		};
		for (const Target& t : targets)
		{
			const MH_STATUS status = MH_CreateHook(t.fn, t.detour, t.original);
			if (status != MH_OK)
			{
				logx::write("allocation tracking: hooking GMalloc failed (%s)", MH_StatusToString(status));
				return false;
			}
		}
		for (const Target& t : targets)
		{
			MH_QueueEnableHook(t.fn);
		}
		const MH_STATUS applied = MH_ApplyQueued();
		if (applied != MH_OK)
		{
			logx::write("allocation tracking: enabling hooks failed (%s)", MH_StatusToString(applied));
			return false;
		}
		installed = true;
		logx::write("allocation tracking on (GMalloc %p)", *gmalloc);
		return true;
	}

	void install_preload_hook(uint8_t* linker)
	{
		if (!installed || original_preload != nullptr)
		{
			return;
		}
		void* archive = linker + ue3::linker::archive;
		void* fn = (*static_cast<void***>(archive))[ue3::linker::preload_slot];
		if (MH_CreateHook(fn, reinterpret_cast<void*>(&detour_preload), reinterpret_cast<void**>(&original_preload)) != MH_OK
			|| MH_EnableHook(fn) != MH_OK)
		{
			original_preload = nullptr;
			logx::write("allocation tracking: ULinkerLoad::Preload hook failed; no per-class attribution");
			return;
		}
		logx::write("allocation tracking: ULinkerLoad::Preload at %p", fn);
	}

	bool active()
	{
		return installed;
	}

	PackageScope::PackageScope(const wchar_t* package) : previous_(current_package)
	{
		if (installed && package != nullptr)
		{
			current_package = tag(logx::narrow(package));
		}
	}

	PackageScope::~PackageScope()
	{
		current_package = previous_;
	}

	ZoneScope::ZoneScope(const char* zone) : previous_(current_zone)
	{
		if (installed)
		{
			current_zone = tag(zone);
		}
	}

	ZoneScope::~ZoneScope()
	{
		current_zone = previous_;
	}

	void report()
	{
		if (!installed)
		{
			return;
		}
		std::unordered_map<uint16_t, uint64_t> by_package;
		std::unordered_map<uint16_t, uint64_t> by_zone;
		std::unordered_map<uint32_t, uint64_t> by_pair;
		std::unordered_map<uint16_t, std::unordered_map<Site, uint64_t, SiteHash>> by_zone_site;
		uint64_t total = 0;
		size_t count = 0;
		for (Shard& s : shards)
		{
			AcquireSRWLockShared(&s.lock);
			for (const auto& [ptr, e] : s.live)
			{
				total += e.size;
				by_package[e.package] += e.size;
				by_zone[e.zone] += e.size;
				by_pair[static_cast<uint32_t>(e.package) << 16 | e.zone] += e.size;
				by_zone_site[e.zone][e.site] += e.size;
			}
			count += s.live.size();
			ReleaseSRWLockShared(&s.lock);
		}

		std::vector<std::string> names;
		{
			std::lock_guard lock(tags_mutex);
			names = tag_names;
		}
		uint64_t mod_total = 0;
		for (const auto& [package, bytes] : by_package)
		{
			if (package != 0 && modlist::is_mod_startup_package(std::wstring(names[package].begin(), names[package].end()).c_str()))
			{
				mod_total += bytes;
			}
		}
		const profiler::Memory m = profiler::memory();
		logx::write("GMalloc live: %.0f MB in %zu allocations (commit %.0f MB); made while loading mod startup packages: %.0f MB",
			mb(total), count, mb(m.commit), mb(mod_total));
		log_top("GMalloc live by object class being loaded", by_zone, 30, [&](uint16_t z) { return names[z]; });
		log_top("GMalloc live by package being loaded", by_package, 30, [&](uint16_t p) { return names[p]; });
		log_top("GMalloc live by package and class", by_pair, 30,
			[&](uint32_t k) { return names[k >> 16] + " / " + names[k & 0xFFFF]; });

		std::vector<std::pair<uint16_t, uint64_t>> zones(by_zone.begin(), by_zone.end());
		std::sort(zones.begin(), zones.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
		for (size_t i = 0; i < (config::track_allocation_sites ? std::min<size_t>(6, zones.size()) : 0); ++i)
		{
			const uint16_t zone = zones[i].first;
			const std::string title = "GMalloc live in class " + names[zone] + " by call site (HatinTimeGame.exe RVAs, innermost first)";
			log_top(title.c_str(), by_zone_site[zone], 12, [](const Site& site) { return logx::describe_exe_stack(site.data(), site.size()); });
		}
	}
}
