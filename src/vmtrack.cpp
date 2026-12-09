#include "vmtrack.h"

#include "log.h"
#include "profiler.h"

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>

namespace vmtrack
{
	namespace
	{
		using NtAllocateVirtualMemoryFn = LONG (NTAPI*)(HANDLE process, PVOID* base, ULONG_PTR zero_bits, PSIZE_T size, ULONG type, ULONG protect);
		NtAllocateVirtualMemoryFn original_allocate = nullptr;

		constexpr size_t frame_count = 8;

		struct Owner
		{
			std::atomic<uintptr_t> base;
			void* frames[frame_count];
		};

		// Fixed, preallocated and lock-free: the hook runs inside heap code that may hold
		// heap locks, so it must neither allocate nor take locks.
		constexpr size_t table_size = 1 << 18;
		Owner* table = nullptr;
		std::atomic<size_t> dropped { 0 };
		// A raw TLS slot rather than thread_local: mingw's emulated TLS allocates on first
		// use in a thread, which would re-enter this hook.
		DWORD in_hook_slot = TLS_OUT_OF_INDEXES;

		size_t slot_of(uintptr_t base)
		{
			return (base >> 16 ^ base >> 30) & (table_size - 1);
		}

		Owner* find_or_claim(uintptr_t base)
		{
			for (size_t i = slot_of(base), probes = 0; probes < 64; i = (i + 1) & (table_size - 1), ++probes)
			{
				uintptr_t current = table[i].base.load(std::memory_order_acquire);
				if (current == 0 && table[i].base.compare_exchange_strong(current, base))
				{
					return &table[i];
				}
				// A failed exchange left the winner's base in `current`.
				if (current == base)
				{
					return &table[i];
				}
			}
			return nullptr;
		}

		const Owner* find(uintptr_t base)
		{
			for (size_t i = slot_of(base), probes = 0; probes < 64; i = (i + 1) & (table_size - 1), ++probes)
			{
				const uintptr_t current = table[i].base.load(std::memory_order_acquire);
				if (current == base)
				{
					return &table[i];
				}
				if (current == 0)
				{
					return nullptr;
				}
			}
			return nullptr;
		}

		LONG NTAPI detour_allocate(HANDLE process, PVOID* base, ULONG_PTR zero_bits, PSIZE_T size, ULONG type, ULONG protect)
		{
			const LONG status = original_allocate(process, base, zero_bits, size, type, protect);
			if (status >= 0 && (type & MEM_RESERVE) != 0 && process == GetCurrentProcess() && base != nullptr && *base != nullptr
				&& TlsGetValue(in_hook_slot) == nullptr)
			{
				TlsSetValue(in_hook_slot, reinterpret_cast<void*>(1));
				if (Owner* owner = find_or_claim(reinterpret_cast<uintptr_t>(*base)))
				{
					void* frames[frame_count] {};
					RtlCaptureStackBackTrace(1, frame_count, frames, nullptr);
					std::copy(frames, frames + frame_count, owner->frames);
				}
				else
				{
					++dropped;
				}
				TlsSetValue(in_hook_slot, nullptr);
			}
			return status;
		}

		struct ModuleInfo
		{
			std::string name;
			bool system;
		};

		std::unordered_map<HMODULE, ModuleInfo> module_cache;

		const ModuleInfo* module_of(const void* address, HMODULE* out)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				static_cast<LPCWSTR>(address), &module))
			{
				return nullptr;
			}
			*out = module;
			auto it = module_cache.find(module);
			if (it == module_cache.end())
			{
				wchar_t path[MAX_PATH] {};
				GetModuleFileNameW(module, path, MAX_PATH);
				const wchar_t* file = wcsrchr(path, L'\\');
				file = file != nullptr ? file + 1 : path;
				// Frames inside these only pass the request on; the caller beyond them owns it.
				static const wchar_t* passthrough[] = { L"ntdll.dll", L"kernelbase.dll", L"kernel32.dll", L"msvcrt.dll", L"ucrtbase.dll" };
				bool system = false;
				for (const wchar_t* p : passthrough)
				{
					system |= _wcsicmp(file, p) == 0;
				}
				it = module_cache.emplace(module, ModuleInfo { logx::narrow(file), system }).first;
			}
			return &it->second;
		}

		// "module" for grouping and "module+offset" of the first caller outside the
		// pass-through modules.
		std::pair<std::string, std::string> describe(const Owner* owner)
		{
			if (owner == nullptr)
			{
				return { "(reserved before tracking)", "(reserved before tracking)" };
			}
			for (void* frame : owner->frames)
			{
				if (frame == nullptr)
				{
					break;
				}
				HMODULE module = nullptr;
				const ModuleInfo* info = module_of(frame, &module);
				if (info == nullptr)
				{
					continue;
				}
				if (!info->system)
				{
					char site[160];
					snprintf(site, sizeof(site), "%s+0x%llx", info->name.c_str(),
						static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frame) - reinterpret_cast<uintptr_t>(module)));
					return { info->name, site };
				}
			}
			return { "(system only)", "(system only)" };
		}

		double mb(uint64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0);
		}
	}

	bool install()
	{
		table = static_cast<Owner*>(VirtualAlloc(nullptr, sizeof(Owner) * table_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
		void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtAllocateVirtualMemory"));
		in_hook_slot = TlsAlloc();
		if (table == nullptr || target == nullptr || in_hook_slot == TLS_OUT_OF_INDEXES)
		{
			logx::write("virtual memory tracking unavailable");
			return false;
		}
		if (MH_CreateHook(target, reinterpret_cast<void*>(&detour_allocate), reinterpret_cast<void**>(&original_allocate)) != MH_OK
			|| MH_EnableHook(target) != MH_OK)
		{
			logx::write("virtual memory tracking: hooking NtAllocateVirtualMemory failed");
			original_allocate = nullptr;
			return false;
		}
		logx::write("virtual memory tracking on");
		return true;
	}

	void report()
	{
		if (original_allocate == nullptr)
		{
			return;
		}
		uint64_t private_commit = 0;
		uint64_t mapped_commit = 0;
		uint64_t image_commit = 0;
		std::unordered_map<std::string, uint64_t> by_module;
		std::unordered_map<std::string, uint64_t> by_site;

		MEMORY_BASIC_INFORMATION mbi {};
		for (auto address = reinterpret_cast<const uint8_t*>(0x10000);
			 VirtualQuery(address, &mbi, sizeof(mbi)) == sizeof(mbi);
			 address = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize)
		{
			if (mbi.RegionSize == 0)
			{
				break;
			}
			if (mbi.State != MEM_COMMIT)
			{
				continue;
			}
			if (mbi.Type == MEM_MAPPED)
			{
				mapped_commit += mbi.RegionSize;
				continue;
			}
			if (mbi.Type == MEM_IMAGE)
			{
				image_commit += mbi.RegionSize;
				continue;
			}
			private_commit += mbi.RegionSize;
			const auto [module, site] = describe(find(reinterpret_cast<uintptr_t>(mbi.AllocationBase)));
			by_module[module] += mbi.RegionSize;
			by_site[site] += mbi.RegionSize;
		}

		const profiler::Memory m = profiler::memory();
		logx::write("committed memory: private %.0f MB, mapped %.0f MB, images %.0f MB (process commit %.0f MB)%s",
			mb(private_commit), mb(mapped_commit), mb(image_commit), mb(m.commit), dropped != 0 ? "; owner table overflowed" : "");
		auto log_top = [](const char* title, const std::unordered_map<std::string, uint64_t>& totals, size_t count)
		{
			std::vector<std::pair<std::string, uint64_t>> sorted(totals.begin(), totals.end());
			std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
			logx::write("%s:", title);
			for (size_t i = 0; i < std::min(count, sorted.size()); ++i)
			{
				logx::write("  %9.1f MB  %s", mb(sorted[i].second), sorted[i].first.c_str());
			}
		};
		log_top("private commit by module that reserved it", by_module, 15);
		log_top("private commit by reserving call site", by_site, 25);
	}
}
