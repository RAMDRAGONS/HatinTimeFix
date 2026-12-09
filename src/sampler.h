#pragma once

#include <cstdint>

// Statistical CPU profiler for the game and rendering threads: suspends each about once a
// millisecond, walks its stack and counts which functions it was in, so a long load or a slow screen can be
// broken down by where the time actually goes, natively and in UnrealScript.
namespace sampler
{
	// Records the calling thread as the one to sample. Call on the game thread.
	void set_game_thread();

	// Records the calling thread as the rendering thread, sampled alongside the game thread.
	void set_render_thread();

	// Starts sampling the game thread; false when a capture is already running.
	bool start();

	// Stops sampling and logs the hottest functions, self and inclusive.
	void stop_and_report(const char* label);

	// Each press of `key` (a Windows virtual-key code) starts or ends a capture.
	void watch_hotkey(int key);

	// The game thread's UnrealScript call stack, kept by a hook on ProcessInternal and read
	// while the thread is suspended; volatile keeps the stores in program order.
	struct ScriptStack
	{
		static constexpr int32_t capacity = 256;
		volatile int32_t depth;
		const void* volatile functions[capacity];
	};
	inline ScriptStack script_stack {};
	inline uint32_t game_thread_id = 0;
}
