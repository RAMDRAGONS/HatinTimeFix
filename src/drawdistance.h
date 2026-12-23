#pragma once

#include <cstdint>

// Draw distances past the 1.2 times that the game's menu stops at, and the setting applied to
// the parts that ignore it.
namespace drawdistance
{
	// The game's setting times the mod's.
	float scale(float game_scale);

	// Levels of detail and the flat impostors of far scenery. An object's static parts store the
	// distances they switch at when it is created and its impostor reads the game's setting every
	// frame, so both are moved through the view, `view` being an FSceneView.
	void extend_detail(uint8_t* view);

	// Around the check of one object against all views. Sprites that stand in for far objects
	// start where the object ends, which the game's setting moves only for the object. Objects
	// are checked on several threads, each one by a single thread.
	class ObjectScope
	{
	public:
		// `object` is an FPrimitiveSceneInfoCompact.
		ObjectScope(uint8_t* object, float game_scale);
		~ObjectScope();
		ObjectScope(const ObjectScope&) = delete;
		ObjectScope& operator=(const ObjectScope&) = delete;

	private:
		float* nearest_;
		float game_nearest_;
	};

	// Around the shader parameters of an FMeshBatch of instanced objects such as grass, which
	// fade out at distances of their own. Rendering thread only.
	class InstanceScope
	{
	public:
		InstanceScope(uint8_t* mesh, float game_scale);
		~InstanceScope();
		InstanceScope(const InstanceScope&) = delete;
		InstanceScope& operator=(const InstanceScope&) = delete;

	private:
		const int32_t** fade_;
		const int32_t* game_fade_;
		int32_t scaled_fade_[2];
	};
}
