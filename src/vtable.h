#pragma once

#include <windows.h>

#include <cstddef>

namespace vtable
{
	// One replaced slot. Several hooks can stack on the same slot.
	template <class Fn>
	struct Hook
	{
		Fn original = nullptr;
		void** table = nullptr;

		// True if the slot leads to `replacement`, also when it already did.
		bool install(void** target, size_t slot, Fn replacement)
		{
			// Hooks stacked on top hide this one, and a second install would close the chain into
			// a loop.
			if (table == target)
			{
				return true;
			}
			DWORD protection = 0;
			if (!VirtualProtect(&target[slot], sizeof(void*), PAGE_READWRITE, &protection))
			{
				return false;
			}
			original = reinterpret_cast<Fn>(target[slot]);
			table = target;
			target[slot] = reinterpret_cast<void*>(replacement);
			VirtualProtect(&target[slot], sizeof(void*), protection, &protection);
			return true;
		}
	};
}
