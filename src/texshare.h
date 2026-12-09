#pragma once

#include <cstdint>

// Mods often ship byte-identical copies of the same texture. All mod textures stay resident
// on the GPU, so every copy costs its full size in video memory and its own upload. This
// gives identical mod textures one shared RHI texture: the first to initialize creates and
// uploads it, later copies take a reference and free their CPU mip data unuploaded.
namespace texshare
{
	void enable(const uint32_t* crc_table);

	// After UTexture::Serialize; remembers textures from mod startup packages.
	void note_texture(const uint8_t* texture);

	// At the end of the initial load, before the device exists and any mod texture uploads:
	// groups the noted textures by size, format and sampled bytes, and hashes in full, in
	// parallel, only those that share a group.
	void prepare();

	// Wraps FTexture2DResource::InitRHI.
	class InitScope
	{
	public:
		explicit InitScope(uint8_t* resource);
		~InitScope();
		InitScope(const InitScope&) = delete;
		InitScope& operator=(const InitScope&) = delete;
	};

	// From the D3D9 RHI's CreateTexture2D: true when it handed out a shared texture in `out`
	// and the caller must not create one.
	bool try_share(void* rhi, void** out, uint32_t size_x, uint32_t size_y, uint32_t format, uint32_t num_mips, uint32_t flags);

	void report();
}
