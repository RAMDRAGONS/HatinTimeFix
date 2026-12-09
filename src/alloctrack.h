#pragma once

#include <cstdint>

// Diagnostic: tracks every live GMalloc allocation and attributes it to the package being
// loaded and the class of the object being deserialised when it was made.
namespace alloctrack
{
	// Hooks GMalloc's Malloc/Realloc/Free; GMalloc must already exist.
	bool install();

	// Hooks ULinkerLoad's FArchive::Preload, found through a live linker's vtable.
	void install_preload_hook(uint8_t* linker);

	bool active();

	// Attribution for allocations made on this thread while the scope is alive.
	class PackageScope
	{
	public:
		explicit PackageScope(const wchar_t* package);
		~PackageScope();

	private:
		uint16_t previous_;
	};

	class ZoneScope
	{
	public:
		explicit ZoneScope(const char* zone);
		~ZoneScope();

	private:
		uint16_t previous_;
	};

	void report();
}
