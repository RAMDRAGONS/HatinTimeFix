#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Fields of the renderer's scene and view objects.
namespace sceneview
{
	// FSceneRenderer depth priority group of the world; the others hold overlays.
	constexpr uint32_t world_group = 1;

	// FViewInfo fields.
	constexpr size_t view_family = 0;             // const FSceneViewFamily*
	constexpr size_t view_state = 8;              // FSceneViewState*
	constexpr size_t view_rect = 112;             // int32 x, y, width, height
	constexpr size_t view_matrix = 144;           // FMatrix, world to view
	constexpr size_t view_projection = 208;       // FMatrix
	constexpr size_t view_translated_view_projection = 592; // FMatrix
	constexpr size_t view_pre_view_translation = 720; // FVector
	constexpr size_t view_origin = 1008;          // FVector4, w 0 for orthographic views
	constexpr size_t view_depth_encoding = 1360;  // FVector4, MinZ_MaxZRatio in shaders
	constexpr size_t view_position_scale_bias = 1376; // FVector4, ScreenPositionScaleBias in shaders
	constexpr size_t view_lod_distance_factor = 1392; // float, then its square
	constexpr size_t view_effect_flags = 1452;    // bit 0: the level allows ambient occlusion

	// FSceneRenderer fields.
	constexpr size_t renderer_show_flags = 48;    // uint64, the second word
	constexpr size_t renderer_views = 108;        // TArray<FViewInfo>
	constexpr size_t renderer_view_count = 116;   // int32
	constexpr size_t renderer_is_capture = 260;   // UBOOL
	constexpr uint64_t unlit_show_flags = 0x20008008; // views the game traces no reflections for

	// FSceneViewState fields: the last screen-space reflections and the view they belong to.
	constexpr size_t state_reflections_view_projection = 624; // FMatrix, from translated world
	constexpr size_t state_reflections_pre_view_translation = 688; // FVector
	constexpr size_t state_reflections = 704;     // FTexture2DRHIRef
	constexpr size_t state_reflections_valid = 728; // UBOOL

	// FSceneRenderTargets fields, both FTexture2DRHIRef.
	constexpr size_t targets_scene_color = 472;
	constexpr size_t targets_reflection_normal = 2068;

	// FSceneViewFamily's first word of show flags.
	constexpr size_t family_show_flags = 32;
	constexpr uint64_t show_ambient_occlusion = 0x80000000000000;

	template <class T>
	T read(const uint8_t* object, size_t offset)
	{
		T value;
		std::memcpy(&value, object + offset, sizeof(T));
		return value;
	}

	// 1 / scale from view space to clip space, for x or y.
	inline float inverse_projection_scale(const uint8_t* view, size_t axis)
	{
		const float scale = read<float>(view, view_projection + axis * 5 * sizeof(float));
		return scale != 0.0f ? 1.0f / scale : 1.0f;
	}
}
