#include "drawdistance.h"

#include "config.h"
#include "sceneview.h"

#include <algorithm>

namespace drawdistance
{
	namespace
	{
		// FPrimitiveSceneInfoCompact field.
		constexpr size_t object_nearest = 60; // float, squared distance below which it is hidden
		// FMeshBatch field: const int32*, where instances start to fade and where they are gone.
		constexpr size_t mesh_instance_fade = 284;

		float square(float value)
		{
			return value * value;
		}
	}

	float scale(float game_scale)
	{
		return game_scale * config::draw_distance;
	}

	void extend_detail(uint8_t* view)
	{
		auto* factor = reinterpret_cast<float*>(view + sceneview::view_lod_distance_factor);
		factor[0] /= config::draw_distance;
		factor[1] = square(factor[0]);
	}

	ObjectScope::ObjectScope(uint8_t* object, float game_scale)
		: nearest_(reinterpret_cast<float*>(object + object_nearest))
		, game_nearest_(*nearest_)
	{
		*nearest_ = game_nearest_ * square(scale(game_scale));
	}

	ObjectScope::~ObjectScope()
	{
		*nearest_ = game_nearest_;
	}

	InstanceScope::InstanceScope(uint8_t* mesh, float game_scale)
		: fade_(reinterpret_cast<const int32_t**>(mesh + mesh_instance_fade))
		, game_fade_(*fade_)
	{
		if (game_fade_ != nullptr)
		{
			for (int i = 0; i < 2; ++i)
			{
				scaled_fade_[i] = static_cast<int32_t>(std::min(static_cast<float>(game_fade_[i]) * scale(game_scale), 1.0e9f));
			}
			*fade_ = scaled_fade_;
		}
	}

	InstanceScope::~InstanceScope()
	{
		*fade_ = game_fade_;
	}
}
