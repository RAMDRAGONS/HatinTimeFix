#pragma once

#include <cstdint>
#include <string>

namespace profiler
{
	struct Memory
	{
		uint64_t private_bytes; // always 0 under Wine
		uint64_t working_set;
		uint64_t peak_working_set;
		uint64_t commit;
		uint64_t peak_commit;
	};

	Memory memory();

	// Logs a timed span with memory and object counts at both ends.
	class Phase
	{
	public:
		explicit Phase(const char* name);
		~Phase();

	private:
		const char* name_;
		double start_;
		Memory mem_;
		int64_t objects_;
	};

	struct PackageSample
	{
		double start;
		Memory mem;
		int64_t objects;
	};

	PackageSample begin_package();
	void end_package(const PackageSample& sample, const wchar_t* filename);

	enum class ModListCall : uint8_t
	{
		Rebuild,            // parsed every mod folder again
		RebuildLoadClasses, // and loaded each ModClass
		CachedCopy,         // deep copy of the cached list
		FastLookup,         // LoadPackage's lookup answered with one entry
		ClassLookup,        // GetModInfoForClass answered with one entry
		ObjectLookup,       // GetModInfoForObject answered with one entry
		ScriptPrepared,     // UnrealScript GetModList given a copy prepared ahead of time
		Count,
	};

	void record_mod_list(ModListCall kind, double seconds, int mods);
	void record_mod_info(const std::wstring& mod_path, bool load_class, double seconds);
	void record_gc(double seconds);

	void summary(const char* reason);
}
