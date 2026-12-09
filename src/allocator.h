#pragma once

// GMalloc adjustments, and the mimalloc-backed tbbmalloc.dll replacement when installed.
namespace allocator
{
	// Finds mi_collect in the loaded tbbmalloc.dll; false with the original TBB.
	bool init();

	// Makes the engine create GMalloc without its critical-section proxy. Must run before
	// the first engine allocation.
	void make_lockless();

	// mi_collect(true): returns freed memory to the OS now instead of on later allocator
	// activity. Logs how much commit it released.
	void collect(const char* reason);

	// collect() at most once per interval, for hooks that fire often.
	void maybe_collect(const char* reason, double min_interval_seconds);
}
