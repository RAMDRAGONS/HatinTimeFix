#pragma once

#include <cstdint>
#include <string>

#include "ue3.h"

// Records which objects in mod startup packages the game actually uses after they load:
// classes it constructs objects of, objects it finds or loads by name, classes handed to
// script by GetAllScriptClasses, and objects other packages import. Everything a session
// never touches is what lazy loading could leave on disk.
namespace usetrace
{
	void set_output_path(const std::wstring& path);

	void on_construct(const void* klass);
	void on_found_by_name(const void* object);
	void on_loaded_by_name(const void* object);
	void on_enumerated(const ue3::FString* base, const ue3::TArray<void*>* classes);
	void on_import(const uint8_t* linker, const void* object);

	// Logs counts and rewrites the output file with one line per used object.
	void report();
}
