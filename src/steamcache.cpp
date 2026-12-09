#include "steamcache.h"

#include "game.h"
#include "log.h"

#include <windows.h>

#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace steamcache
{
	namespace
	{
		// ISteamUGC vtable slots, as called by GetGameModInfoFromFile.
		constexpr size_t slot_num_subscribed = 70;
		constexpr size_t slot_subscribed = 71;
		constexpr size_t slot_item_state = 72;
		constexpr size_t slot_install_info = 73;

		using NumSubscribedFn = uint32_t (*)(void* self);
		using SubscribedFn = uint32_t (*)(void* self, uint64_t* ids, uint32_t max);
		using ItemStateFn = uint32_t (*)(void* self, uint64_t id);
		using InstallInfoFn = bool (*)(void* self, uint64_t id, uint64_t* size_on_disk, char* folder, uint32_t folder_size, uint32_t* timestamp);

		NumSubscribedFn original_num_subscribed = nullptr;
		SubscribedFn original_subscribed = nullptr;
		ItemStateFn original_item_state = nullptr;
		InstallInfoFn original_install_info = nullptr;
		void** patched_vtable = nullptr;

		struct InstallInfo
		{
			bool ok;
			uint64_t size_on_disk;
			std::string folder;
			uint32_t timestamp;
		};

		std::mutex mutex;
		DWORD active_thread = 0;
		bool have_subscribed = false;
		std::vector<uint64_t> subscribed;
		std::unordered_map<uint64_t, uint32_t> states;
		std::unordered_map<uint64_t, InstallInfo> installs;
		uint64_t asked = 0;
		uint64_t answered = 0;

		bool caching()
		{
			return active_thread != 0 && GetCurrentThreadId() == active_thread;
		}

		// Caller holds `mutex`.
		void load_subscribed(void* self)
		{
			if (have_subscribed)
			{
				return;
			}
			const uint32_t count = original_num_subscribed(self);
			subscribed.resize(count);
			subscribed.resize(count != 0 ? original_subscribed(self, subscribed.data(), count) : 0);
			have_subscribed = true;
			asked += 2;
		}

		uint32_t num_subscribed(void* self)
		{
			if (!caching())
			{
				return original_num_subscribed(self);
			}
			std::lock_guard lock(mutex);
			load_subscribed(self);
			++answered;
			return static_cast<uint32_t>(subscribed.size());
		}

		uint32_t get_subscribed(void* self, uint64_t* ids, uint32_t max)
		{
			if (!caching())
			{
				return original_subscribed(self, ids, max);
			}
			std::lock_guard lock(mutex);
			load_subscribed(self);
			++answered;
			const uint32_t n = std::min<uint32_t>(max, static_cast<uint32_t>(subscribed.size()));
			std::memcpy(ids, subscribed.data(), n * sizeof(uint64_t));
			return n;
		}

		uint32_t item_state(void* self, uint64_t id)
		{
			if (!caching())
			{
				return original_item_state(self, id);
			}
			std::lock_guard lock(mutex);
			auto it = states.find(id);
			if (it == states.end())
			{
				++asked;
				it = states.emplace(id, original_item_state(self, id)).first;
			}
			else
			{
				++answered;
			}
			return it->second;
		}

		bool install_info(void* self, uint64_t id, uint64_t* size_on_disk, char* folder, uint32_t folder_size, uint32_t* timestamp)
		{
			if (!caching() || folder == nullptr || folder_size == 0)
			{
				return original_install_info(self, id, size_on_disk, folder, folder_size, timestamp);
			}
			std::lock_guard lock(mutex);
			auto it = installs.find(id);
			if (it == installs.end())
			{
				++asked;
				std::vector<char> buffer(std::max<uint32_t>(folder_size, 1024), '\0');
				InstallInfo info {};
				info.ok = original_install_info(self, id, &info.size_on_disk, buffer.data(), static_cast<uint32_t>(buffer.size()), &info.timestamp);
				buffer.back() = '\0';
				info.folder = buffer.data();
				it = installs.emplace(id, std::move(info)).first;
			}
			else
			{
				++answered;
			}
			const InstallInfo& info = it->second;
			if (size_on_disk != nullptr)
			{
				*size_on_disk = info.size_on_disk;
			}
			if (timestamp != nullptr)
			{
				*timestamp = info.timestamp;
			}
			const size_t n = std::min<size_t>(info.folder.size(), folder_size - 1);
			std::memcpy(folder, info.folder.data(), n);
			folder[n] = '\0';
			return info.ok;
		}

		void patch(void** vtable, size_t slot, void* detour, void** original)
		{
			DWORD old = 0;
			if (VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old))
			{
				*original = vtable[slot];
				vtable[slot] = detour;
				VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
			}
		}
	}

	void attach()
	{
		if (patched_vtable != nullptr)
		{
			return;
		}
		void* ugc = game::sym.steam_ugc != nullptr ? *game::sym.steam_ugc : nullptr;
		if (ugc == nullptr && game::sym.steam_ugc_accessor != nullptr)
		{
			ugc = game::sym.steam_ugc_accessor[2];
		}
		if (ugc == nullptr)
		{
			return;
		}
		// Every ISteamUGC instance shares this vtable, so patching it covers both pointers.
		void** vtable = *static_cast<void***>(ugc);
		patch(vtable, slot_num_subscribed, reinterpret_cast<void*>(&num_subscribed), reinterpret_cast<void**>(&original_num_subscribed));
		patch(vtable, slot_subscribed, reinterpret_cast<void*>(&get_subscribed), reinterpret_cast<void**>(&original_subscribed));
		patch(vtable, slot_item_state, reinterpret_cast<void*>(&item_state), reinterpret_cast<void**>(&original_item_state));
		patch(vtable, slot_install_info, reinterpret_cast<void*>(&install_info), reinterpret_cast<void**>(&original_install_info));
		if (original_num_subscribed != nullptr && original_subscribed != nullptr && original_item_state != nullptr && original_install_info != nullptr)
		{
			patched_vtable = vtable;
			logx::write("steam cache: attached to ISteamUGC %p", ugc);
		}
	}

	RebuildScope::RebuildScope()
	{
		attach();
		std::lock_guard lock(mutex);
		active_thread = GetCurrentThreadId();
		have_subscribed = false;
		subscribed.clear();
		states.clear();
		installs.clear();
		asked = 0;
		answered = 0;
	}

	RebuildScope::~RebuildScope()
	{
		std::lock_guard lock(mutex);
		active_thread = 0;
		if (asked + answered != 0)
		{
			logx::write("steam cache: %llu ISteamUGC calls made, %llu answered from the cache", static_cast<unsigned long long>(asked),
				static_cast<unsigned long long>(answered));
		}
	}
}
