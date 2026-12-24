#include "hudmask.h"

#include "game.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace hudmask
{
	namespace
	{
		// FCanvas fields.
		constexpr size_t canvas_transforms = 64; // 80 bytes each, starting with the matrix
		constexpr size_t canvas_transform_count = 72;
		constexpr size_t canvas_part_width = 100;
		constexpr size_t canvas_part_height = 104;
		constexpr size_t canvas_has_part = 108;
		constexpr size_t transform_size = 80;
		constexpr size_t matrix_size = 64;
		// Mask region: left, top, right and bottom, then the matrix they are drawn with.
		constexpr int region_matrix = 4;

		constexpr size_t rhi_clear = 0x4D0;
		using ClearFn = void (*)(void* rhi, uint32_t clear_color, const float* color, uint32_t clear_depth, float depth, uint32_t clear_stencil, uint32_t stencil);

		template <class T>
		T read(const uint8_t* object, size_t offset)
		{
			T value;
			std::memcpy(&value, object + offset, sizeof(value));
			return value;
		}
	}

	bool available()
	{
		return game::sym.dynamic_rhi != nullptr;
	}

	void clear()
	{
		void* rhi = *game::sym.dynamic_rhi;
		constexpr float color[4] = {};
		const auto* vtable = *static_cast<const uint8_t* const*>(rhi);
		read<ClearFn>(vtable, rhi_clear)(rhi, 0, color, 0, 0.0f, 1, 0);
	}

	Region::Region(const uint8_t* canvas, const float* region)
		: region_(region)
	{
		const int32_t count = read<int32_t>(canvas, canvas_transform_count);
		if (read<int32_t>(canvas, canvas_has_part) == 0 || count <= 0)
		{
			return;
		}
		const int32_t width = read<int32_t>(canvas, canvas_part_width);
		const int32_t height = read<int32_t>(canvas, canvas_part_height);
		const uint8_t* transform = read<const uint8_t*>(canvas, canvas_transforms) + transform_size * static_cast<size_t>(count - 1);
		// TODO: a region pushed under a rotated or scaled transform can reach into the other
		// player's part. Cutting it would take a second stencil value instead of a rectangle.
		if (width < 0 || height < 0 || std::memcmp(region + region_matrix, transform, matrix_size) != 0)
		{
			return;
		}
		std::memcpy(cut_, region, sizeof(cut_));
		cut_[0] = std::clamp(cut_[0], 0.0f, static_cast<float>(width));
		cut_[1] = std::clamp(cut_[1], 0.0f, static_cast<float>(height));
		cut_[2] = std::clamp(cut_[2], 0.0f, static_cast<float>(width));
		cut_[3] = std::clamp(cut_[3], 0.0f, static_cast<float>(height));
		region_ = cut_;
	}
}
