#pragma once

// Diagnostic: attributes committed virtual memory outside GMalloc (graphics driver, Direct3D,
// heaps) to the module whose code first reserved each region.
namespace vmtrack
{
	// Hooks NtAllocateVirtualMemory to remember who reserved each allocation base.
	bool install();

	// Walks the address space and logs committed bytes by owner module.
	void report();
}
