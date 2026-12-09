#include "allocator.h"

#include "game.h"
#include "log.h"
#include "profiler.h"

#include <windows.h>

namespace allocator
{
	namespace
	{
		using CollectFn = void (*)(bool force);
		CollectFn mi_collect = nullptr;
		double last_collect = -1.0e9;

		double mb(int64_t bytes)
		{
			return static_cast<double>(bytes) / (1024.0 * 1024.0);
		}
	}

	void make_lockless()
	{
		void** vtable = game::sym.malloc_tbb_vtable;
		if (vtable == nullptr || game::sym.gmalloc == nullptr)
		{
			return;
		}
		if (*game::sym.gmalloc != nullptr)
		{
			logx::write("allocator: GMalloc already exists; its lock stays");
			return;
		}
		// FMalloc::IsInternallyThreadSafe; the stub it points at is shared with unrelated
		// classes, so only this vtable's slot is redirected.
		constexpr size_t is_thread_safe_slot = 15;
		DWORD old = 0;
		if (!VirtualProtect(&vtable[is_thread_safe_slot], sizeof(void*), PAGE_READWRITE, &old))
		{
			return;
		}
		vtable[is_thread_safe_slot] = reinterpret_cast<void*>(+[](void*) -> uint32_t { return 1; });
		VirtualProtect(&vtable[is_thread_safe_slot], sizeof(void*), old, &old);
		logx::write("allocator: GMalloc will be created without its lock");
	}

	bool init()
	{
		const HMODULE tbb = GetModuleHandleW(L"tbbmalloc.dll");
		mi_collect = tbb != nullptr ? reinterpret_cast<CollectFn>(reinterpret_cast<void*>(GetProcAddress(tbb, "mi_collect"))) : nullptr;
		logx::write(mi_collect != nullptr ? "allocator: mimalloc tbbmalloc.dll replacement found" : "allocator: original tbbmalloc.dll");
		return mi_collect != nullptr;
	}

	void collect(const char* reason)
	{
		if (mi_collect == nullptr)
		{
			return;
		}
		const profiler::Memory before = profiler::memory();
		const double start = logx::now();
		mi_collect(true);
		last_collect = logx::now();
		const profiler::Memory after = profiler::memory();
		logx::write("allocator collect (%s): %.3f s, commit %.0f -> %.0f MB (%+.0f MB)", reason, last_collect - start,
			mb(before.commit), mb(after.commit), mb(static_cast<int64_t>(after.commit) - static_cast<int64_t>(before.commit)));
	}

	void maybe_collect(const char* reason, double min_interval_seconds)
	{
		if (logx::now() - last_collect >= min_interval_seconds)
		{
			collect(reason);
		}
	}
}
