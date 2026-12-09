#pragma once

#include "ue3.h"

#include <cstdint>
#include <string>

namespace modlist
{
	// Runs after the engine built the startup package list: records which names belong to
	// mods (and which mods are disabled), and with SkipDisabledMods drops disabled mods'
	// packages so they are neither loaded nor rooted.
	void on_startup_package_names(ue3::TArray<ue3::FString>* names);

	bool is_mod_startup_package(const wchar_t* package_name);
	size_t mod_startup_package_count();

	// Folder of a mod that was disabled when the startup list was built.
	bool is_disabled_path(const std::wstring& mod_path);

	bool fast_lookup_available();

	// Answers UObject::LoadPackage's GetLocallyInstalledModList call with only the mod that
	// owns `package_name` (or none), instead of a deep copy of every installed mod. Uses
	// the same matching rules and the same lock as the engine.
	void fast_lookup(ue3::TArray<uint8_t>* out, const wchar_t* package_name);

	// The same answer for GetModInfoForClass: the first mod whose ModClass is `mod_class`.
	void class_lookup(ue3::TArray<uint8_t>* out, const void* mod_class);

	// The same answer for GetModInfoForObject: the first mod whose script package name is
	// the FName `package` (compared as FNames, as the engine does).
	void package_name_lookup(ue3::TArray<uint8_t>* out, uint64_t package);

	std::wstring lower(const wchar_t* s);
}
