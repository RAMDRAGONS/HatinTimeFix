#include "texstrip.h"

#include "game.h"

#include <atomic>

namespace texstrip
{
	namespace
	{
		thread_local uint8_t* current_texture = nullptr;
		std::atomic<uint64_t> source_art_textures { 0 };
		std::atomic<uint64_t> source_art_bytes { 0 };
	}

	TextureScope::TextureScope(uint8_t* texture, uint8_t* archive)
		: previous_(current_texture)
	{
		current_texture = ue3::object::field<int32_t>(archive, ue3::archive::is_loading) != 0 ? texture : nullptr;
	}

	TextureScope::~TextureScope()
	{
		current_texture = previous_;
	}

	bool is_source_art(const uint8_t* bulk)
	{
		return current_texture != nullptr && bulk == current_texture + ue3::texture2d::source_art;
	}

	void on_source_art_skipped(const uint8_t* bulk)
	{
		const bool separate_file = (ue3::object::field<uint32_t>(bulk, ue3::bulk::flags) & ue3::bulk::flag_separate_file) != 0;
		const int32_t bytes = ue3::object::field<int32_t>(bulk, ue3::bulk::size_on_disk);
		if (separate_file || bytes <= 0)
		{
			return;
		}
		source_art_textures.fetch_add(1, std::memory_order_relaxed);
		source_art_bytes.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
	}

	Totals source_art_totals()
	{
		return { source_art_textures.load(std::memory_order_relaxed), source_art_bytes.load(std::memory_order_relaxed) };
	}
}
