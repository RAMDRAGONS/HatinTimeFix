#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Package images built off the game thread. For a compressed package the engine discards
// any preloaded copy and re-reads the file through its one async IO thread, which
// decompresses chunk by chunk while the game thread spins. Here a reader thread reads
// each package once, in load order, and a worker pool decompresses it block by block into
// an uncompressed image whose summary no longer asks for decompression. The image is put
// in the engine's preload map just before ULinkerLoad::CreateLoader looks for it, so the
// linker reads it as an ordinary in-memory package.
//
// Startup reads follow the order the previous startup claimed images in (the startup
// packages plus everything loaded inside them, such as mod shader caches), a window ahead
// of loading. Packages that order does not know are slotted in after their neighbours,
// with their mod's shader caches read right behind them. Other synchronous package loads
// (maps, anything not read ahead) are built on demand while the game thread waits, still
// decompressed in parallel.
namespace preload
{
	// Where the order of the previous startup's loads is kept.
	void set_manifest_path(const std::wstring& path);

	// From PreloadStartupPackage: true when the package was queued here instead.
	bool on_preload_request(const wchar_t* package_name);

	// From ULinkerLoad::CreateLoader before it runs: registers this linker's image in the
	// engine's preload map, waiting for it if needed. False leaves loading to the engine.
	bool provide(uint8_t* linker);

	// Startup packages are loaded: drops read-ahead images nobody claimed.
	void on_startup_packages_done();

	void report();

	// Lower-case full path, as keys of files are compared here.
	std::wstring file_key(const wchar_t* path);

	// Reads `size` bytes at `offset` of a package as the engine sees it, decompressing the
	// package's compressed chunks where it is stored compressed. Any thread.
	bool read_logical(const std::wstring& key, uint64_t offset, uint32_t size, uint8_t* out);

	// Decompresses data in the engine's chunked format (FArchive::SerializeCompressed):
	// a tag, block size and totals, then a size pair per block and the blocks.
	bool uncompress_chunked(uint32_t method, const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size);
}
