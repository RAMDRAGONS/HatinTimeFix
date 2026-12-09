#pragma once

#include <cstdint>

// Skips UTexture::SourceArt, the editor's full-size source image, which the modding tools'
// cooker leaves in mod textures. Only the editor reads it; the game would otherwise read
// gigabytes of it during startup.
namespace texstrip
{
	// Marks the texture whose UTexture::Serialize is running on this thread.
	class TextureScope
	{
	public:
		TextureScope(uint8_t* texture, uint8_t* archive);
		~TextureScope();
		TextureScope(const TextureScope&) = delete;
		TextureScope& operator=(const TextureScope&) = delete;

	private:
		uint8_t* previous_;
	};

	// Whether FUntypedBulkData::Serialize is about to load the current texture's SourceArt.
	bool is_source_art(const uint8_t* bulk);

	// After FUntypedBulkData::Serialize skipped it.
	void on_source_art_skipped(const uint8_t* bulk);

	struct Totals
	{
		uint64_t textures;
		uint64_t bytes;
	};

	// Payload bytes as stored in the packages.
	Totals source_art_totals();
}
