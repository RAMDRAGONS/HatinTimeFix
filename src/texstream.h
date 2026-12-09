#pragma once

#include <cstdint>

#include "ue3.h"

// Mod textures are cooked never to stream, so every mip of every mod texture is read at
// startup and stays in video memory. This leaves a mod texture's large mips in its package
// and makes the texture streamable: the engine's texture streaming brings them in when they
// are needed, and those reads are served here from the (often compressed) package file.
// Anything else that asks for a skipped mip gets it read on the spot.
//
// Mod sounds' compressed audio is likewise left in the package and read when the sound
// first plays.
namespace texstream
{
	// Settings from the ini; false leaves textures and sounds alone.
	bool enable();

	// From FUntypedBulkData::Serialize for bulk data of a mod startup package: leaves a
	// texture mip's or a sound's payload in the package and returns true, or returns false
	// for the caller to load it as usual.
	bool try_defer(uint8_t* bulk, uint8_t* archive, uint8_t* owner, uintptr_t name, uint32_t index);

	// FUntypedBulkData::LoadDataIntoMemory: true when `bulk` was left in its package and
	// has been read into `dest`.
	bool load(const uint8_t* bulk, void* dest);

	// FAsyncIOSystemBase::QueueIORequest for a mip left in its package: queues the read
	// here, sets `id` and returns true.
	bool queue_read(const ue3::FString* filename, uint64_t offset, uint32_t size, uint32_t uncompressed_size, void* dest,
		uint32_t compression, volatile int32_t* counter, uint64_t& id);

	// [TextureStreaming] PoolSize as the engine reads it, in MB: raised to fit the mod
	// textures that now stream.
	int pool_size(int configured);

	// Wraps UTexture2D::CreateResource. For a cooked package the engine only streams a
	// texture whose package its package file cache can name, and it cannot name most mod
	// packages; an uncooked package streams from its linker's file. The scope presents the
	// package of a texture with mips left behind as uncooked for the call, then checks that
	// the texture came out streamable.
	class CreateScope
	{
	public:
		explicit CreateScope(uint8_t* texture);
		~CreateScope();
		CreateScope(const CreateScope&) = delete;
		CreateScope& operator=(const CreateScope&) = delete;

	private:
		uint8_t* texture_ = nullptr;
		uint8_t* package_ = nullptr;
		uint32_t flags_ = 0;
	};

	void report();
}
