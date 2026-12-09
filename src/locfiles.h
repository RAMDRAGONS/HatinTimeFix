#pragma once

#include "ue3.h"

#include <cstdint>

// Localize() looks a key up in <path>\<LANG>\<Package>.<lang> for every localization path,
// and there is one per installed mod. Each file name it has not seen before costs a
// config-cache entry plus a CreateFileW, which adds up to hundreds of thousands of probes
// for files that do not exist. This lists each such folder once and answers for missing
// files without touching the disk or the config cache.
namespace locfiles
{
	// True when `filename` has the localization layout and is known not to exist.
	bool known_missing(const wchar_t* filename);

	// The config cache is creating an entry for `filename`, so it exists from now on.
	void note_created(const wchar_t* filename);

	// While alive, GSys->LocalizationPaths holds only the paths that have a localization
	// file for `package` in `lang` or INT, in their original order. Localize and
	// LoadLocalized try every path in turn, one per installed mod, and the rest could
	// only miss. Nests; other threads wait while one is alive.
	class PathScope
	{
	public:
		PathScope(const wchar_t* package, const wchar_t* lang);
		~PathScope();
		PathScope(const PathScope&) = delete;
		PathScope& operator=(const PathScope&) = delete;

	private:
		bool active_ = false;
		ue3::FString* previous_data_ = nullptr;
		int32_t previous_num_ = 0;
	};

	// Installed mods changed: folders are listed again on next use.
	void invalidate();

	void report();
}
